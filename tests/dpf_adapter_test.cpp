/*
 * PitchLab - DPF adapter tests (Package I): DPF1..DPF22.
 *
 * Built only when PL_WITH_DPF=ON and PL_BUILD_TESTS=ON. The plugin class is
 * compiled with PL_DPF_TEST_HOOKS, which exposes deterministic prepare/run/
 * service hooks and disables the background service thread.
 */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "DpfClapNoteExprTranslator.hpp"
#include "DpfX11ResizeHelper.hpp"
#include "PitchLabDpfPlugin.hpp"
#include "pl_chord_detect.h"
#include "pl_fft.h"
#include "pl_harmony.h"
#include "pl_lpc.h"
#include "pl_params.h"
#include "pl_rt_guard.h"
#include "pl_voice_pool.h"

// DPF globals normally set by a host before constructing a plugin instance.
START_NAMESPACE_DISTRHO
extern uint32_t d_nextBufferSize;
extern double d_nextSampleRate;
END_NAMESPACE_DISTRHO

namespace {

int g_failures = 0;

void printRtViolations()
{
    const int n = pl_rt_guard_violation_count();
    if (n <= 0)
        return;
    std::printf("  RT-GUARD: %d Verstoesse\n", n);
    for (int i = 0; i < n; ++i)
    {
        const char* phase = nullptr;
        const char* kind = nullptr;
        if (pl_rt_guard_violation_at(i, &phase, &kind))
            std::printf("    #%d %s (%s)\n", i,
                        (phase != nullptr) ? phase : "?",
                        (kind != nullptr) ? kind : "?");
    }
}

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

    check(pl_params_count() == PL_PARAM_COUNT && PL_PARAM_COUNT == 105,
          "PL_PARAM_COUNT == 105 == pl_params_count()");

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
    check(allOk, "alle 105 Parameter: symbol/name/min/max/def/hints/enumValues");

    /* WP-116: harmonySlot9..16 roundtrip cleanly (non-contiguous enum gap!). */
    {
        bool slotOk = true;
        for (int k = 0; k < PL_HARMONY_MAX_CUSTOM_SLOTS; ++k)
        {
            const PL_ParamId id = pl_params_harmony_slot_id(k);
            const float want = static_cast<float>((k % 8) + 1);
            plugin.testSetParameter(id, want);
            if (std::fabs(plugin.testGetParameter(id) - want) >= 1.0e-4f)
                slotOk = false;
        }
        check(slotOk, "harmonySlot1..16 Roundtrip (DPF1)");
    }

    /* WP-98/WP-99c: Parameter an Index 70 (Roundtrip, jetzt 0..50 %). */
    plugin.testSetParameter(PL_PARAM_HUMANIZE_FORMANT_SPREAD, 35.0f);
    check(std::fabs(plugin.testGetParameter(PL_PARAM_HUMANIZE_FORMANT_SPREAD)
                    - 35.0f) < 1.0e-4f,
          "DPF Parameter-Index 70 (humanizeFormantSpread) Roundtrip");

    /* WP-99c: neuer Attack-Retrigger an Index 80. */
    plugin.testSetParameter(PL_PARAM_HUMANIZE_RETRIGGER_MS, 50.0f);
    check(std::fabs(plugin.testGetParameter(PL_PARAM_HUMANIZE_RETRIGGER_MS)
                    - 50.0f) < 1.0e-4f,
          "DPF Parameter-Index 80 (humanizeRetriggerMs) Roundtrip");

    /* WP-99: Fixed Stack - Pitch Mode 6 plus die neun angehaengten
     * Parameter (Indizes 71..79) muessen unveraendert durchlaufen. */
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 6.0f);
    check(std::fabs(plugin.testGetParameter(PL_PARAM_PITCH_SOURCE) - 6.0f)
              < 1.0e-4f,
          "DPF pitchSource Index 6 (Fixed Stack) Roundtrip");
    plugin.testSetParameter(PL_PARAM_STACK_SLOT_1, -12.0f);
    plugin.testSetParameter(PL_PARAM_STACK_SLOT_8, 24.0f);
    plugin.testSetParameter(PL_PARAM_STACK_FILL, 0.0f);
    check(std::fabs(plugin.testGetParameter(PL_PARAM_STACK_SLOT_1) + 12.0f)
              < 1.0e-4f
              && std::fabs(plugin.testGetParameter(PL_PARAM_STACK_SLOT_8)
                           - 24.0f) < 1.0e-4f
              && std::fabs(plugin.testGetParameter(PL_PARAM_STACK_FILL))
                     < 1.0e-4f,
          "DPF stackSlot1/stackSlot8/stackFill Roundtrip");

    /* WP-100c: Portamento ist ein stetiger Integer-Parameter -1..501. */
    {
        Parameter p;
        plugin.testInitParameter(PL_PARAM_PORTAMENTO_MODE, p);
        check(near(p.ranges.min, -1.0f) && near(p.ranges.max, 501.0f)
                  && near(p.ranges.def, -1.0f)
                  && (p.hints & kParameterIsInteger) != 0,
              "DPF portamentoMode int -1..501, default -1");
        plugin.testSetParameter(PL_PARAM_PORTAMENTO_MODE, 75.0f);
        check(std::fabs(plugin.testGetParameter(PL_PARAM_PORTAMENTO_MODE)
                        - 75.0f) < 1.0e-4f,
              "DPF portamentoMode 75 ms Roundtrip");
    }

    /* WP-110: Voice Character an Index 82, 0..100 %, Default 0 %. */
    {
        check(pl_params_index_of("voiceCharacter") == 82,
              "DPF voiceCharacter descriptor index 82");
        plugin.testSetParameter(PL_PARAM_VOICE_CHARACTER, 42.0f);
        check(std::fabs(plugin.testGetParameter(PL_PARAM_VOICE_CHARACTER)
                        - 42.0f) < 1.0e-4f,
              "DPF Parameter-Index 82 (voiceCharacter) Roundtrip");
    }

    check(std::strcmp(static_cast<const char*>(plugin.testGetState("phaseLockMode")), "1") == 0,
          "State phaseLockMode default '1'");
    check(std::strcmp(static_cast<const char*>(plugin.testGetState("schemaVersion")), "2") == 0,
          "State schemaVersion '2'");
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

    /* Paket I.4b: the DSP-load telemetry must stay finite and non-negative. */
    const float dspLoad = plugin.telemetry().getDspLoad();
    check(std::isfinite(dspLoad) && dspLoad >= 0.0f,
          "DSP-Last endlich und >= 0 (DPF2)");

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
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 0.0f); /* Phase Vocoder */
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
        check(std::strcmp(static_cast<const char*>(s1.key), "schemaVersion") == 0
                  && std::strcmp(static_cast<const char*>(s1.defaultValue), "2") == 0,
              "initState(1) key == schemaVersion, default '2'");
        plugin.testSetState("schemaVersion", "1");
        check(std::strcmp(static_cast<const char*>(plugin.testGetState("schemaVersion")), "2") == 0,
              "setState schemaVersion '1' akzeptiert; getState bleibt '2'");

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

// ---------------------------------------------------------------------------
// DPF5 - UI preview keyboard + telemetry bridge
// ---------------------------------------------------------------------------
void testDpf5PreviewTelemetry()
{
    std::printf("DPF5 - Preview-Keyboard + Telemetrie\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);

    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 3.0f);  // MIDI_POLY
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 4.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    plugin.testSetParameter(PL_PARAM_FORMANT_MODE, 1.0f);  // Bewahren
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 1.0f);  // PSOLA (LPC-Pfad)
    for (int i = 0; i < 4; ++i)
        plugin.testService();

    std::vector<float> inL(kBlock, 0.0f), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock, 0.0f), outR(kBlock, 0.0f);
    const float* ip[2] = { inL.data(), inR.data() };
    float* op[2] = { outL.data(), outR.data() };
    uint32_t nOut = 0;

    /* The preview queue itself must round-trip lock-free. */
    check(plugin.telemetry().pushPreviewNote(64, true), "Preview Note-On eingereiht");
    {
        DpfTelemetryBridge::PreviewEvent peek[4];
        const uint32_t got = plugin.telemetry().popPreviewNotes(peek, 4);
        check(got == 1 && peek[0].note == 64 && peek[0].on == 1,
              "Preview-Queue liefert Note-On (SPSC)");
    }

    /* Service runs BEFORE the audio guard: reconfiguration allocates.
     * A short pre-roll lets any pending 15-ms crossfade swap finish so the
     * preview note lands on the final active engine. */
    plugin.testService();
    for (int b = 0; b < 40; ++b)
        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);

    pl_rt_guard_reset();
    pl_rt_guard_enter("dpf5 preview");

    /* Preview Note-On from the UI clickable keyboard. */
    check(plugin.telemetry().pushPreviewNote(64, true), "Preview Note-On erneut eingereiht");
    for (int b = 0; b < 40; ++b)
        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);

    PL_UiState st {};
    bool haveUi = plugin.telemetry().getUi(st);
    check(haveUi, "PL_UiState lesbar");
    check(st.activeVoices >= 1, "Preview-Note erzeugt klingende Stimme");

    /* Paket I.4: per-voice applied factor telemetry. */
    bool anyVoiceFactor = false;
    bool voiceFactorFinite = true;
    for (int v = 0; v < PL_MAX_VOICES; ++v)
    {
        if (st.voiceState[v] == PL_VOICE_IDLE
            || st.voiceState[v] == PL_VOICE_PRIMING)
            continue;
        if (!std::isfinite(st.voiceFactor[v]))
            voiceFactorFinite = false;
        if (st.voiceFactor[v] > 0.0f)
            anyVoiceFactor = true;
    }
    check(anyVoiceFactor, "voiceFactor > 0 fuer klingende Stimme (Telemetrie)");
    check(voiceFactorFinite, "voiceFactor endlich (Telemetrie)");

    bool finite = std::isfinite(st.f0) && std::isfinite(st.confidence)
               && std::isfinite(st.effectiveFactor)
               && std::isfinite(st.bbHarmRms) && std::isfinite(st.bbPercRms)
               && std::isfinite(st.lpcBurstGain) && std::isfinite(st.agcGain)
               && std::isfinite(st.transientBypassEnv);
    check(finite, "Telemetrie endlich (f0/conf/bb/gain)");

    /* MIDI-In monitor via regular host MIDI events. */
    MidiEvent m[4];
    std::memset(m, 0, sizeof(m));
    m[0].frame = 0;  m[0].size = 3; m[0].data[0] = 0xB0; m[0].data[1] = 1;   m[0].data[2] = 64;
    m[1].frame = 0;  m[1].size = 3; m[1].data[0] = 0xE0; m[1].data[1] = 0x7F; m[1].data[2] = 0x7F;
    m[2].frame = 0;  m[2].size = 2; m[2].data[0] = 0xD0; m[2].data[1] = 100;
    m[3].frame = 0;  m[3].size = 3; m[3].data[0] = 0xB0; m[3].data[1] = 64;  m[3].data[2] = 127;
    plugin.testRun(ip, op, kBlock, m, 4, nullptr, 0, &nOut);
    plugin.telemetry().getUi(st);
    check(std::fabs(st.modWheelIn - (64.0f / 127.0f)) < 1e-4f, "CC1 Mod-Wheel gespiegelt");
    check(st.pitchWheelIn > 0.99f, "Pitch-Wheel gespiegelt");
    check(std::fabs(st.aftertouchIn - (100.0f / 127.0f)) < 1e-4f, "Aftertouch gespiegelt");
    check(st.sustainIn == 1, "CC64 Sustain gespiegelt");

    /* Release the sustain pedal again, otherwise a held note never stops. */
    MidiEvent su {};
    su.frame = 0; su.size = 3; su.dataExt = nullptr;
    su.data[0] = 0xB0; su.data[1] = 64; su.data[2] = 0;
    plugin.testRun(ip, op, kBlock, &su, 1, nullptr, 0, &nOut);
    plugin.telemetry().getUi(st);
    check(st.sustainIn == 0, "CC64 Sustain wieder geloest");

    /* Formant diagnostics: must not crash and stay finite when present. */
    float srcK[64] = {}, nnK[64] = {};
    float factor = 1.0f;
    const int nk = plugin.telemetry().getFormantDiag(srcK, nnK, 64, &factor);
    bool formantFinite = std::isfinite(factor);
    for (int i = 0; i < nk && i < 64; ++i)
    {
        if (!std::isfinite(srcK[i]) || !std::isfinite(nnK[i]))
            formantFinite = false;
    }
    check(formantFinite, "Formant-Diag endlich (oder leer)");

    /* Preview Note-Off releases the voice again. */
    check(plugin.telemetry().pushPreviewNote(64, false), "Preview Note-Off eingereiht");
    for (int b = 0; b < 160; ++b)
        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
    plugin.telemetry().getUi(st);
    check(st.activeVoices == 0, "Preview-Note-Off loest die Stimme");

    pl_rt_guard_exit();
    plugin.testService();
    check(pl_rt_guard_violation_count() == 0,
          "0 RT-Guard-Verstoesse (Preview + Telemetrie)");

    /* Paket I.4b: DSP-load telemetry stays finite and non-negative. */
    const float dspLoad = plugin.telemetry().getDspLoad();
    check(std::isfinite(dspLoad) && dspLoad >= 0.0f,
          "DSP-Last endlich und >= 0 (DPF5)");
}

// ---------------------------------------------------------------------------
// DPF6 - Analyzer-/Spektrum-Mathematik + Stability (ASan/LeakSmoke)
// ---------------------------------------------------------------------------
void testDpf6AnalyzerStability()
{
    std::printf("DPF6 - Analyzer-/Spektrum-Mathematik\n");

    const int n = 2048;
    void* fft = nullptr;
    check(pl_rfft_create(&fft, n) == 1, "pl_rfft_create(2048)");

    std::vector<float> td(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        td[static_cast<size_t>(i)] =
            0.5f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);

    std::vector<float_complex> fd(static_cast<size_t>(n / 2 + 1));
    pl_rfft_forward(fft, td.data(), fd.data());

    float maxMag = 0.0f;
    int maxBin = -1;
    bool finite = true;
    for (int i = 0; i < n / 2 + 1; ++i)
    {
        const float mag = std::abs(fd[static_cast<size_t>(i)]);
        if (!std::isfinite(mag)) finite = false;
        if (mag > maxMag) { maxMag = mag; maxBin = i; }
    }
    check(finite, "RFFT-Magnituden endlich");
    check(maxMag > 1.0f, "RFFT-Pegel plausibel");
    check(maxBin == 19, "440-Hz-Peak im erwarteten Bin (19)");

    pl_rfft_destroy(&fft);
    check(fft == nullptr, "pl_rfft_destroy setzt Handle auf NULL");

    /* Telemetry snapshot must be finite immediately after construction. */
    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    for (int i = 0; i < 3; ++i)
        plugin.testService();
    PL_UiState st {};
    const bool haveUi = plugin.telemetry().getUi(st);
    check(haveUi, "PL_UiState nach Konstruktion lesbar");
    check(std::isfinite(st.lpcBurstGain) && std::isfinite(st.agcGain),
          "Telemetrie-Startwerte endlich");

    /* Paket I.4: an active NN formant model locks the LPC order to 64, while
     * Classic LPC keeps honouring the user's order. */
    {
        PL_VoicePool* pool = pl_voice_pool_create();
        check(pool != nullptr, "Voice-Pool erzeugt");
        if (pool != nullptr)
        {
            pl_voice_pool_set_motor(pool, PL_VOICE_MOTOR_PSOLA);
            pl_voice_pool_prepare(pool, 48000.0, 1);
            pl_voice_pool_set_lpc_order(pool, 12);
            PL_LpcShared* shared = pl_voice_pool_get_lpc_shared(pool);
            check(shared != nullptr && pl_lpc_shared_get_order(shared) == 12,
                  "Classic LPC haelt Nutzerordnung 12");

            pl_voice_pool_set_formant_mode(pool, 1);  /* Preserve */
            pl_voice_pool_set_formant_model(pool, 1); /* NN model 1 */
            if (pl_voice_pool_get_formant_model(pool) > 0)
            {
                check(shared != nullptr
                          && pl_lpc_shared_get_order(shared) == 64,
                      "NN-Formantmodell sperrt LPC-Order auf 64");
                /* A later user order must stay locked while NN is active. */
                pl_voice_pool_set_lpc_order(pool, 12);
                check(shared != nullptr
                          && pl_lpc_shared_get_order(shared) == 64,
                      "set_lpc_order(12) bleibt bei NN auf 64");
                pl_voice_pool_set_formant_model(pool, 0); /* Classic */
                check(shared != nullptr
                          && pl_lpc_shared_get_order(shared) == 12,
                      "Classic Modell stellt Ordnung 12 wieder her");
            }
            else
                std::printf("  SKIP: NN-Formantmodell nicht einkompiliert\n");

            pl_voice_pool_destroy(&pool);
            check(pool == nullptr, "Voice-Pool freigegeben");
        }
    }
}

// ---------------------------------------------------------------------------
// DPF7 - Scale-Harmonizer end-to-end (WP-81a)
// ---------------------------------------------------------------------------
void testDpf7HarmonyScale()
{
    std::printf("DPF7 - Scale-Harmonizer (A Nat. Minor, Triad + Bass)\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 4.0f);   // Scale
    plugin.testSetParameter(PL_PARAM_HARMONY_KEY, 9.0f);    // A
    plugin.testSetParameter(PL_PARAM_HARMONY_SCALE, 1.0f);  // Natural Minor
    plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 6.0f);// Triad + Bass
    plugin.testSetParameter(PL_PARAM_HARMONY_TRACK, 0.0f);  // Follow Vibrato
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 8.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, 0.0f);

    for (int i = 0; i < 6; ++i)
        plugin.testService();

    std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock), outR(kBlock, 0.0f);
    /* Continuous phase across blocks: restarting the sine at every block
     * boundary would inject a strong 187.5 Hz (block-rate) component and the
     * detector would lock to that instead of the 220 Hz test tone. */
    double phase = 0.0;
    const double phaseInc = 2.0 * 3.14159265358979323846 * 220.0 / 48000.0;

    const float* ip[2] = { inL.data(), inR.data() };
    float* op[2] = { outL.data(), outR.data() };
    uint32_t nOut = 0;
    float peakOut = 0.0f;
    bool finiteOut = true;

    pl_rt_guard_reset();
    pl_rt_guard_enter("dpf7 harmony");

    for (int b = 0; b < 320; ++b)
    {
        for (int i = 0; i < kBlock; ++i)
            inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                std::sin(phase + phaseInc * static_cast<double>(i)));
        phase = std::fmod(phase + phaseInc * static_cast<double>(kBlock),
                          2.0 * 3.14159265358979323846);

        plugin.testService();
        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
        for (int i = 0; i < kBlock; ++i)
        {
            const float y = outL[static_cast<size_t>(i)];
            if (!std::isfinite(y)) finiteOut = false;
            peakOut = std::max(peakOut, std::fabs(y));
        }
    }

    pl_rt_guard_exit();

    PL_UiState st {};
    const bool haveUi = plugin.telemetry().getUi(st);
    std::printf("  INFO: f0 %.2f Hz note %d voiced %d confidence %.3f\n",
                st.f0, st.note, st.voiced, st.confidence);
    check(haveUi, "PL_UiState lesbar (Scale)");
    check(finiteOut, "Ausgang endlich (Scale)");
    check(peakOut > 1e-4f, "Ausgang nicht stumm (Scale)");
    check(st.harmonyMask != 0, "Harmony-Maske gesetzt");
    check(st.harmonyRoot == 9, "Harmony-Grundton = A (9)");

    /* A3 (57) mit Triad + Bass in A natuerlich Moll:
     *   Bass       -> A2   (57-12)  = -12 st -> 0.5
     *   Low 3rd    -> F3   (zwei diatonische Schritte abwaerts) = -4 st
     *   High 3rd   -> C4   (zwei diatonische Schritte aufwaerts) = +3 st
     * (Der Plan nennt -3/+3; in einer natuerlichen Mollskala ist die untere
     * Terz von A aus F, also -4 Halbtoene. Diatonisches Stepping ist hier
     * die verbindliche Semantik, siehe harmony_test H2.) */
    const float wantBass = 0.5f;
    const float wantLow  = std::pow(2.0f, -4.0f / 12.0f);
    const float wantHigh = std::pow(2.0f,  3.0f / 12.0f);

    bool sawBass = false, sawLow = false, sawHigh = false;
    int nonIdle = 0;
    bool factorsFinite = true;
    for (int v = 0; v < PL_MAX_VOICES; ++v)
    {
        if (st.voiceState[v] == PL_VOICE_IDLE
            || st.voiceState[v] == PL_VOICE_PRIMING)
            continue;
        ++nonIdle;
        const float f = st.voiceFactor[v];
        if (!std::isfinite(f)) factorsFinite = false;
        std::printf("  INFO: voice %d note %d state %d factor %.5f\n",
                    v, st.voiceNote[v], st.voiceState[v], f);
        if (std::fabs(f - wantBass) < 1e-3f) sawBass = true;
        if (std::fabs(f - wantLow)  < 1e-3f) sawLow  = true;
        if (std::fabs(f - wantHigh) < 1e-3f) sawHigh = true;
    }

    check(nonIdle >= 3, "mindestens 3 aktive Harmony-Stimmen");
    check(factorsFinite, "voiceFactor[] endlich");
    check(sawBass, "Bass-Faktor 0.5 (-12 st)");
    check(sawLow,  "Low-3rd-Faktor ~0.794 (-4 st, diatonisch)");
    check(sawHigh, "High-3rd-Faktor ~1.189 (+3 st)");
    check(st.harmonyRole[0] == PL_HROLE_BASS, "Slot 0 Rolle Bass");
    check(st.harmonyRole[1] == PL_HROLE_LOW_3RD, "Slot 1 Rolle -3rd");
    check(st.harmonyRole[2] == PL_HROLE_HIGH_3RD, "Slot 2 Rolle +3rd");
    check(pl_rt_guard_violation_count() == 0,
          "0 RT-Guard-Verstoesse im Scale-Pfad");
}

// ---------------------------------------------------------------------------
// DPF8 - Klickfreier Legato-Uebergang bei Glide = 0 ms (WP-81a Smooth-Fix)
// ---------------------------------------------------------------------------
void testDpf8HarmonyLegato()
{
    std::printf("DPF8 - Scale-Harmonizer: klickfreier C4->D4->E4-Uebergang\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 4.0f);    // Scale
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f);    // WSOLA
    plugin.testSetParameter(PL_PARAM_HARMONY_KEY, 0.0f);     // C
    plugin.testSetParameter(PL_PARAM_HARMONY_SCALE, 0.0f);   // Major
    plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 5.0f); // Triad Close
    plugin.testSetParameter(PL_PARAM_HARMONY_TRACK, 1.0f);   // Snap to Note
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 4.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    plugin.testSetParameter(PL_PARAM_GLIDE_MS, 0.0f);        // harter Sprung ohne Fix
    plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, 0.0f);

    for (int i = 0; i < 6; ++i)
        plugin.testService();

    std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock), outR(kBlock, 0.0f);
    const float* ip[2] = { inL.data(), inR.data() };
    float* op[2] = { outL.data(), outR.data() };
    uint32_t nOut = 0;

    const double twoPi = 2.0 * 3.14159265358979323846;
    double phase = 0.0;

    bool finiteOut = true;
    bool voicesIntact = true;
    float peakOut = 0.0f;
    float prevSample = 0.0f;
    bool havePrev = false;
    float maxJumpSteady = 0.0f;
    float maxJumpTrans = 0.0f;
    PL_UiState lastUi {};

    auto renderNote = [&](double f, int nBlocks, float* jumpSink) {
        const double inc = twoPi * f / 48000.0;
        for (int b = 0; b < nBlocks; ++b)
        {
            for (int i = 0; i < kBlock; ++i)
                inL[static_cast<size_t>(i)] =
                    0.30f * static_cast<float>(
                        std::sin(phase + inc * static_cast<double>(i)));
            phase = std::fmod(phase + inc * static_cast<double>(kBlock), twoPi);

            /* Kein service() innerhalb des RT-Guards: die Konfiguration steht
             * nach dem Warm-up, der Audio-Pfad muss allokationsfrei sein. */
            plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);

            for (int i = 0; i < kBlock; ++i)
            {
                const float y = outL[static_cast<size_t>(i)];
                if (!std::isfinite(y))
                    finiteOut = false;
                peakOut = std::max(peakOut, std::fabs(y));
                if (havePrev && jumpSink != nullptr)
                    *jumpSink = std::max(*jumpSink, std::fabs(y - prevSample));
                prevSample = y;
                havePrev = true;
            }

            PL_UiState st {};
            if (plugin.telemetry().getUi(st))
            {
                lastUi = st;
                for (int v = 0; v < 2; ++v)
                {
                    if (st.voiceState[v] == PL_VOICE_PRIMING
                        || st.voiceState[v] == PL_VOICE_IDLE)
                        voicesIntact = false;
                }
            }
        }
    };

    pl_rt_guard_reset();
    pl_rt_guard_enter("dpf8 harmony legato");

    /* Warm-up: Rollen auf C4 einrasten und Priming abschliessen (~1.6 s). */
    renderNote(261.625565, 300, nullptr);

    /* Messphasen (200 ms = 38 x 5.33 ms): steady C4, dann C4->D4, D4->E4. */
    voicesIntact = true;
    renderNote(261.625565, 38, &maxJumpSteady);
    renderNote(293.664768, 38, &maxJumpTrans);   // C4 -> D4
    renderNote(329.627557, 38, &maxJumpTrans);   // D4 -> E4
    /* Nachlauf auf E4: Harmonien sollen der Note folgen (nicht mehr 69). */
    renderNote(329.627557, 76, &maxJumpSteady);

    pl_rt_guard_exit();

    const bool haveUi = plugin.telemetry().getUi(lastUi);

    std::printf("  INFO: peak %.5f  maxJump steady %.5f  transition %.5f\n",
                peakOut, maxJumpSteady, maxJumpTrans);
    std::printf("  INFO: note %d/%d state %d/%d factor %.4f/%.4f\n",
                lastUi.voiceNote[0], lastUi.voiceNote[1],
                lastUi.voiceState[0], lastUi.voiceState[1],
                lastUi.voiceFactor[0], lastUi.voiceFactor[1]);

    check(haveUi, "PL_UiState lesbar (DPF8)");
    check(finiteOut, "Ausgang endlich (DPF8)");
    check(peakOut > 1e-4f, "Ausgang nicht stumm (DPF8)");
    check(voicesIntact, "Stimmen 0/1 nie IDLE/PRIMING waehrend der Messung");
    check(maxJumpTrans < 0.15f, "kein harter Sample-Sprung an den Uebergaengen");
    check(lastUi.voiceState[0] == PL_VOICE_ACTIVE
              && lastUi.voiceState[1] == PL_VOICE_ACTIVE,
          "beide Harmony-Stimmen am Ende aktiv");
    check(lastUi.voiceNote[0] != 69 || lastUi.voiceNote[1] != 69,
          "Harmony-Noten folgen der Eingangstonhoehe");
    printRtViolations();
    check(pl_rt_guard_violation_count() == 0,
          "0 RT-Guard-Verstoesse im Legato-Pfad");
}

// ---------------------------------------------------------------------------
// DPF9 - MIDI Chord: E7b5 live erkannt, Wechsel zu Am klickfrei
// ---------------------------------------------------------------------------
void testDpf9MidiChord()
{
    std::printf("DPF9 - MIDI Chord: E7b5 -> Am klickfrei, 0 Priming-Dropouts\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 5.0f);      // MIDI Chord
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f);      // WSOLA
    plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 6.0f);    // Triad + Bass
    plugin.testSetParameter(PL_PARAM_HARMONY_TRACK, 1.0f);      // Snap to Note
    plugin.testSetParameter(PL_PARAM_HARMONY_CHORD_HOLD, 1.0f); // On
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 4.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    plugin.testSetParameter(PL_PARAM_GLIDE_MS, 0.0f);
    plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, 0.0f);

    for (int i = 0; i < 8; ++i)
        plugin.testService();

    std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock), outR(kBlock, 0.0f);
    const float* ip[2] = { inL.data(), inR.data() };
    float* op[2] = { outL.data(), outR.data() };
    uint32_t nOut = 0;

    const double twoPi = 2.0 * 3.14159265358979323846;
    const double inc = twoPi * 329.627557 / 48000.0;   // E4
    double phase = 0.0;
    bool finiteOut = true;
    bool voicesIntact = true;
    float peakOut = 0.0f;
    float prevSample = 0.0f;
    float maxJump = 0.0f;
    bool havePrev = false;
    PL_UiState lastUi {};

    auto noteEvent = [](MidiEvent& e, int note, bool on) {
        e.frame = 0;
        e.size = 3;
        e.dataExt = nullptr;
        e.data[0] = on ? 0x90 : 0x80;
        e.data[1] = static_cast<uint8_t>(note & 0x7F);
        e.data[2] = on ? 100 : 0;
    };

    auto renderBlock = [&](const MidiEvent* ev, uint32_t nEv, bool measureJump) {
        for (int i = 0; i < kBlock; ++i)
            inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                std::sin(phase + inc * static_cast<double>(i)));
        phase = std::fmod(phase + inc * static_cast<double>(kBlock), twoPi);

        /* Kein service() innerhalb des RT-Guards: die Konfiguration steht
         * bereits, der Audio-Pfad selbst muss allokationsfrei bleiben. */
        plugin.testRun(ip, op, kBlock, ev, nEv, nullptr, 0, &nOut);

        for (int i = 0; i < kBlock; ++i)
        {
            const float y = outL[static_cast<size_t>(i)];
            if (!std::isfinite(y))
                finiteOut = false;
            peakOut = std::max(peakOut, std::fabs(y));
            if (havePrev && measureJump)
                maxJump = std::max(maxJump, std::fabs(y - prevSample));
            prevSample = y;
            havePrev = true;
        }

        PL_UiState st {};
        if (plugin.telemetry().getUi(st))
            lastUi = st;
    };

    pl_rt_guard_reset();
    pl_rt_guard_enter("dpf9 midi chord");

    /* Engine warm-up without notes. */
    for (int b = 0; b < 60; ++b)
        renderBlock(nullptr, 0, false);

    /* E7b5: E3, G#3, Bb3, D4. */
    {
        MidiEvent ev[4];
        noteEvent(ev[0], 52, true);
        noteEvent(ev[1], 56, true);
        noteEvent(ev[2], 58, true);
        noteEvent(ev[3], 62, true);
        renderBlock(ev, 4, false);
    }
    /* WP-102: nach den 4 Note-Ons mindestens 28 ms Settling abwarten
     * (7 Bloecke a 5.33 ms = 37.3 ms, vorher 2 Bloecke = 16 ms). */
    for (int b = 0; b < 6; ++b)
        renderBlock(nullptr, 0, false);

    PL_UiState stE {};
    plugin.telemetry().getUi(stE);
    check(stE.chordRootPc == 4 && stE.chordQuality == PL_CHORD_7B5,
          "E7b5 erkannt (Root E, Quality 7b5)");
    check(stE.chordQuality == PL_CHORD_7B5,
          "Quality ist PL_CHORD_7B5");

    /* Warm-up der drei Harmonierollen auf den E7b5-Akkordtoenen. */
    for (int b = 0; b < 240; ++b)
        renderBlock(nullptr, 0, false);

    PL_UiState stChord {};
    plugin.telemetry().getUi(stChord);
    const uint16_t e7b5Mask = stChord.harmonyMask;
    int nonIdle = 0;
    bool factorsFinite = true;
    bool tonesInChord = true;
    for (int v = 0; v < PL_MAX_VOICES; ++v)
    {
        if (v < 3
            && (stChord.voiceState[v] == PL_VOICE_IDLE
                || stChord.voiceState[v] == PL_VOICE_PRIMING))
            voicesIntact = false;
        if (stChord.voiceState[v] == PL_VOICE_IDLE
            || stChord.voiceState[v] == PL_VOICE_PRIMING)
            continue;
        ++nonIdle;
        if (!std::isfinite(stChord.voiceFactor[v]))
            factorsFinite = false;
        if (stChord.voiceNote[v] >= 0)
        {
            const int pc = stChord.voiceNote[v] % 12;
            if ((e7b5Mask & (uint16_t)(1u << pc)) == 0)
                tonesInChord = false;
        }
    }

    check(nonIdle >= 3, "mindestens 3 klingende E7b5-Harmoniestimmen");
    check(factorsFinite, "voiceFactor[] endlich (E7b5)");
    check(tonesInChord, "alle Stimmen liegen auf E7b5-Akkordtoenen");
    check(stChord.harmonyRoot == 4, "harmonyRoot == E (4)");

    /* Live-Wechsel zu Am (A2, C3, E3); alte Toene loslassen, neue greifen. */
    {
        MidiEvent ev[7];
        noteEvent(ev[0], 52, false);
        noteEvent(ev[1], 56, false);
        noteEvent(ev[2], 58, false);
        noteEvent(ev[3], 62, false);
        noteEvent(ev[4], 45, true);
        noteEvent(ev[5], 48, true);
        noteEvent(ev[6], 52, true);
        renderBlock(ev, 7, true);
    }
    for (int b = 0; b < 60; ++b)
        renderBlock(nullptr, 0, true);

    PL_UiState stAm {};
    plugin.telemetry().getUi(stAm);

    pl_rt_guard_exit();

    std::printf("  INFO: peak %.5f  maxJump %.5f  chord %d/%d/%d -> %d/%d/%d\n",
                peakOut, maxJump,
                stE.chordRootPc, static_cast<int>(stE.chordQuality),
                static_cast<int>(stE.chordHeld),
                stAm.chordRootPc, static_cast<int>(stAm.chordQuality),
                static_cast<int>(stAm.chordHeld));

    check(finiteOut, "Ausgang endlich (DPF9)");
    check(peakOut > 1e-4f, "Ausgang nicht stumm (DPF9)");
    check(maxJump < 0.15f, "kein harter Sample-Sprung beim E7b5->Am-Wechsel");
    check(stAm.chordRootPc == 9 && stAm.chordQuality == PL_CHORD_MIN,
          "Am erkannt (Root A, Quality min)");
    check(stAm.chordHeld == 0, "Am ist live, nicht nur gehalten");
    check(voicesIntact, "keine Harmony-Stimme faellt auf PRIMING/IDLE zurueck");
    printRtViolations();
    check(pl_rt_guard_violation_count() == 0,
          "0 RT-Guard-Verstoesse im MIDI-Chord-Pfad");
}

// ---------------------------------------------------------------------------
// DPF10 - SATB Choir + Pitch Pull end-to-end (WP-81c)
// ---------------------------------------------------------------------------
void testDpf10ChoirPull()
{
    std::printf("DPF10 - SATB Choir + Pitch Pull (Scale, C Major)\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 4.0f);     // Scale
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f);     // WSOLA
    plugin.testSetParameter(PL_PARAM_HARMONY_KEY, 0.0f);      // C
    plugin.testSetParameter(PL_PARAM_HARMONY_SCALE, 0.0f);    // Major
    plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 10.0f); // SATB Choir
    plugin.testSetParameter(PL_PARAM_HARMONY_TRACK, 100.0f);  // Pitch Snap
    plugin.testSetParameter(PL_PARAM_HARMONY_PULL_SEC, 1.0f); // 1 s pull
    plugin.testSetParameter(PL_PARAM_HARMONY_AVOID_LEAD, 1.0f);
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 8.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    plugin.testSetParameter(PL_PARAM_GLIDE_MS, 0.0f);
    plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, 0.0f);

    for (int i = 0; i < 8; ++i)
        plugin.testService();

    std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock), outR(kBlock, 0.0f);
    const float* ip[2] = { inL.data(), inR.data() };
    float* op[2] = { outL.data(), outR.data() };
    uint32_t nOut = 0;

    const double twoPi = 2.0 * 3.14159265358979323846;
    const double inc = twoPi * 220.0 / 48000.0;   // A3
    double phase = 0.0;
    bool finiteOut = true;
    float peakOut = 0.0f;
    PL_UiState lastUi {};

    pl_rt_guard_reset();
    pl_rt_guard_enter("dpf10 choir pull");

    for (int b = 0; b < 360; ++b)
    {
        for (int i = 0; i < kBlock; ++i)
            inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                std::sin(phase + inc * static_cast<double>(i)));
        phase = std::fmod(phase + inc * static_cast<double>(kBlock), twoPi);

        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
        for (int i = 0; i < kBlock; ++i)
        {
            const float y = outL[static_cast<size_t>(i)];
            if (!std::isfinite(y))
                finiteOut = false;
            peakOut = std::max(peakOut, std::fabs(y));
        }

        PL_UiState st {};
        if (plugin.telemetry().getUi(st))
            lastUi = st;
    }

    pl_rt_guard_exit();

    bool bassInRange = false;
    bool leadAvoided = true;
    int choirVoices = 0;
    for (int v = 0; v < PL_MAX_VOICES; ++v)
    {
        if (lastUi.harmonyRole[v] == PL_HROLE_NONE)
            continue;
        ++choirVoices;
        if (lastUi.harmonyRole[v] == PL_HROLE_BASS)
        {
            if (lastUi.voiceNote[v] >= 40 && lastUi.voiceNote[v] <= 48)
                bassInRange = true;
        }
        if (lastUi.voiceNote[v] == 57)
            leadAvoided = false;
    }

    std::printf("  INFO: peak %.5f  choir voices %d  mask %u\n",
                peakOut, choirVoices, static_cast<unsigned>(lastUi.harmonyMask));
    check(finiteOut, "Ausgang endlich (DPF10)");
    check(peakOut > 1e-4f, "Ausgang nicht stumm (DPF10)");
    check(lastUi.harmonyMask != 0, "Harmony-Maske gesetzt (DPF10)");
    check(lastUi.harmonyRoot == 0, "Harmony-Grundton C (DPF10)");
    check(choirVoices >= 4, "mindestens vier Choir-Stimmen (DPF10)");
    check(bassInRange, "Bass-Stimme bleibt in G1..D3 (DPF10)");
    check(leadAvoided, "Avoid Lead haelt die Stimmen von A3 (DPF10)");
    printRtViolations();
    check(pl_rt_guard_violation_count() == 0,
          "0 RT-Guard-Verstoesse im Choir-Pfad (DPF10)");

    /* WP-81d: Center-Bass bei 100 % Spread. Ein einzelner Bass-Slot muss auf
     * L und R exakt denselben Pegel liefern (Dead Center). Dafuer wird das
     * Eingangssignal identisch auf beide Kanaele gegeben. */
    plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 15.0f); // Custom Choir
    for (int k = 0; k < PL_HARMONY_MAX_CUSTOM_SLOTS; ++k)
        plugin.testSetParameter(
            pl_params_harmony_slot_id(k),
            (k == 0) ? 1.0f : 0.0f);                          // Slot 1 = Bass
    plugin.testSetParameter(PL_PARAM_SPREAD, 100.0f);
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 8.0f);
    for (int i = 0; i < 8; ++i)
        plugin.testService();

    double sumL = 0.0, sumR = 0.0;
    phase = 0.0;
    pl_rt_guard_reset();
    pl_rt_guard_enter("dpf10 center bass");
    for (int b = 0; b < 240; ++b)
    {
        for (int i = 0; i < kBlock; ++i)
        {
            const float v = 0.30f * static_cast<float>(
                std::sin(phase + inc * static_cast<double>(i)));
            inL[static_cast<size_t>(i)] = v;
            inR[static_cast<size_t>(i)] = v;
        }
        phase = std::fmod(phase + inc * static_cast<double>(kBlock), twoPi);
        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
        for (int i = 0; i < kBlock; ++i)
        {
            const double l = outL[static_cast<size_t>(i)];
            const double r = outR[static_cast<size_t>(i)];
            sumL += l * l;
            sumR += r * r;
        }
    }
    pl_rt_guard_exit();
    {
        const double n = 240.0 * static_cast<double>(kBlock);
        const double rmsL = std::sqrt(sumL / n);
        const double rmsR = std::sqrt(sumR / n);
        std::printf("  INFO: center bass rmsL %.6f rmsR %.6f\n", rmsL, rmsR);
        check(std::fabs(rmsL - rmsR) < 1e-4,
              "Center-Bass bei 100 % Spread: L == R (DPF10)");
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse beim Center-Bass (DPF10)");
    }

    /* WP-81d: Big Choir (8v) mit Max Voices = 8 laeuft endlich, nicht stumm
     * und mit acht Stimmen. */
    plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 16.0f); // Big Choir (8v)
    for (int i = 0; i < 8; ++i)
        plugin.testService();
    bool bigFinite = true;
    float bigPeak = 0.0f;
    PL_UiState bigUi {};
    phase = 0.0;
    pl_rt_guard_reset();
    pl_rt_guard_enter("dpf10 big choir");
    for (int b = 0; b < 240; ++b)
    {
        for (int i = 0; i < kBlock; ++i)
        {
            const float v = 0.30f * static_cast<float>(
                std::sin(phase + inc * static_cast<double>(i)));
            inL[static_cast<size_t>(i)] = v;
            inR[static_cast<size_t>(i)] = v;
        }
        phase = std::fmod(phase + inc * static_cast<double>(kBlock), twoPi);
        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
        for (int i = 0; i < kBlock; ++i)
        {
            const float y = outL[static_cast<size_t>(i)];
            if (!std::isfinite(y))
                bigFinite = false;
            bigPeak = std::max(bigPeak, std::fabs(y));
        }
        PL_UiState st {};
        if (plugin.telemetry().getUi(st))
            bigUi = st;
    }
    pl_rt_guard_exit();
    {
        int bigVoices = 0;
        for (int v = 0; v < PL_MAX_VOICES; ++v)
            if (bigUi.harmonyRole[v] != PL_HROLE_NONE)
                ++bigVoices;
        std::printf("  INFO: big choir peak %.5f voices %d\n",
                    bigPeak, bigVoices);
        check(bigFinite, "Big Choir (8v): Ausgang endlich (DPF10)");
        check(bigPeak > 1e-4f, "Big Choir (8v): nicht stumm (DPF10)");
        check(bigVoices == 8, "Big Choir (8v): acht Stimmen (DPF10)");
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse im Grosschor (DPF10)");
    }

}

// ---------------------------------------------------------------------------
// DPF10b - WP-81e Zero-Spike: C4 -> E4 ueber gehaltenem MIDI-Akkord
// ---------------------------------------------------------------------------
void testDpf10bZeroSpike()
{
    std::printf("DPF10b - Zero-Spike: C4 -> E4 ueber gehaltenem MIDI-Akkord\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 5.0f);      // MIDI Chord
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f);      // WSOLA
    plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 10.0f);  // SATB Choir
    plugin.testSetParameter(PL_PARAM_HARMONY_TRACK, 100.0f);   // Snap
    plugin.testSetParameter(PL_PARAM_HARMONY_PULL_SEC, 0.0f);  // Off
    plugin.testSetParameter(PL_PARAM_HARMONY_MOTION, 0.0f);    // Pad
    plugin.testSetParameter(PL_PARAM_HARMONY_CHORD_HOLD, 1.0f);
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 8.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    plugin.testSetParameter(PL_PARAM_GLIDE_MS, 0.0f);
    plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, 0.0f);
    for (int i = 0; i < 8; ++i)
        plugin.testService();

    std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock), outR(kBlock, 0.0f);
    const float* ip[2] = { inL.data(), inR.data() };
    float* op[2] = { outL.data(), outR.data() };
    uint32_t nOut = 0;

    const double twoPi = 2.0 * 3.14159265358979323846;
    double phase = 0.0;

    auto midiNote = [](MidiEvent& e, int note, bool on) {
        e.frame = 0;
        e.size = 3;
        e.dataExt = nullptr;
        e.data[0] = on ? 0x90 : 0x80;
        e.data[1] = static_cast<uint8_t>(note & 0x7F);
        e.data[2] = on ? 100 : 0;
    };

    auto renderFreq = [&](double f, const MidiEvent* ev, uint32_t nEv) {
        const double incB = twoPi * f / 48000.0;
        for (int i = 0; i < kBlock; ++i)
            inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                std::sin(phase + incB * static_cast<double>(i)));
        phase = std::fmod(phase + incB * static_cast<double>(kBlock), twoPi);
        plugin.testRun(ip, op, kBlock, ev, nEv, nullptr, 0, &nOut);
    };

    MidiEvent chordEv[4];
    midiNote(chordEv[0], 48, true);
    midiNote(chordEv[1], 52, true);
    midiNote(chordEv[2], 55, true);
    midiNote(chordEv[3], 60, true);

    pl_rt_guard_reset();
    pl_rt_guard_enter("dpf10b zero spike");
    /* Engine-/Detektor-Warm-up wie in DPF9, erst dann der Akkord. */
    for (int b = 0; b < 60; ++b)
        renderFreq(261.625565, nullptr, 0);
    renderFreq(261.625565, chordEv, 4);          // C4 + gehaltener C-Dur-Akkord
    for (int b = 0; b < 240; ++b)
        renderFreq(261.625565, nullptr, 0);

    PL_UiState before {};
    plugin.telemetry().getUi(before);

    /* 30 Bloecke (160 ms) nach dem Sprung: Der Detektor laeuft nach, der
     * Entprell-Commit liegt bei 28 ms. In JEDEM dieser Bloecke muss
     * f0 * voiceFactor die gehaltene Chornote treffen. Genau hier scheiterte
     * die alte Architektur (eingefrorener Faktor = +4-st-Zacken). */
    int checked = 0;
    bool noSpike = true;
    bool detectorCaughtUp = false;
    for (int b = 0; b < 30; ++b)
    {
        renderFreq(329.627557, nullptr, 0);
        PL_UiState st {};
        plugin.telemetry().getUi(st);
        if (st.f0 > 300.0f)
            detectorCaughtUp = true;
        for (int v = 0; v < PL_MAX_VOICES; ++v)
        {
            if (before.voiceState[v] != PL_VOICE_ACTIVE
                || before.voiceNote[v] < 0)
                continue;
            if (st.voiceFactor[v] <= 0.0f)
                continue;
            if (b == 0)
                ++checked;
            const double targetHz = 440.0 * std::pow(2.0,
                (static_cast<double>(before.voiceNote[v]) - 69.0) / 12.0);
            const double heardHz = static_cast<double>(st.f0)
                * static_cast<double>(st.voiceFactor[v]);
            if (std::fabs(heardHz - targetHz) / targetHz >= 0.02)
                noSpike = false;
        }
    }
    pl_rt_guard_exit();

    std::printf("  INFO: zero-spike checked %d voices (chord %d mask %u)\n",
                checked, static_cast<int>(before.chordRootPc),
                static_cast<unsigned>(before.harmonyMask));
    check(checked >= 3, "mindestens drei aktive Chornoten (Zero-Spike)");
    check(detectorCaughtUp, "Detektor folgt dem Sprung innerhalb von 160 ms");
    check(noSpike, "Melodiesprung C4->E4: kein Pitch-Zacke (< 2 %)");
    check(pl_rt_guard_violation_count() == 0,
          "0 RT-Guard-Verstoesse im Zero-Spike-Pfad (DPF10b)");
}

// ---------------------------------------------------------------------------
// DPF11 - WP-81f: Chord Hold across engine/prepare restart + full NN-k64
// ---------------------------------------------------------------------------
void testDpf11ChordHoldAndNn64()
{
    std::printf("DPF11 - Chord Hold ueber Neustart + NN-k64 (Classic/Default/Nicolas)\n");

    /* ---- Part A: held chord survives engine/window + prepare restart ------ */
    {
        PitchLabDpfPlugin plugin;
        plugin.testPrepare(48000.0, kBlock);
        plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 5.0f);       // MIDI Chord
        plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f);       // WSOLA
        plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 6.0f);    // Triad + Bass
        plugin.testSetParameter(PL_PARAM_HARMONY_TRACK, 1.0f);      // Snap
        plugin.testSetParameter(PL_PARAM_HARMONY_CHORD_HOLD, 1.0f); // On
        plugin.testSetParameter(PL_PARAM_MAX_VOICES, 4.0f);
        plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
        plugin.testSetParameter(PL_PARAM_GLIDE_MS, 0.0f);
        plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, 0.0f);
        for (int i = 0; i < 8; ++i)
            plugin.testService();

        std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
        std::vector<float> outL(kBlock), outR(kBlock, 0.0f);
        const float* ip[2] = { inL.data(), inR.data() };
        float* op[2] = { outL.data(), outR.data() };
        uint32_t nOut = 0;

        const double twoPi = 2.0 * 3.14159265358979323846;
        const double inc = twoPi * 261.625565 / 48000.0;   // sung C4
        double phase = 0.0;
        bool finiteOut = true;
        float peakOut = 0.0f;
        PL_UiState lastUi {};

        auto noteEvent = [](MidiEvent& e, int note, bool on) {
            e.frame = 0;
            e.size = 3;
            e.dataExt = nullptr;
            e.data[0] = on ? 0x90 : 0x80;
            e.data[1] = static_cast<uint8_t>(note & 0x7F);
            e.data[2] = on ? 100 : 0;
        };

        auto renderBlock = [&](const MidiEvent* ev, uint32_t nEv) {
            for (int i = 0; i < kBlock; ++i)
                inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                    std::sin(phase + inc * static_cast<double>(i)));
            phase = std::fmod(phase + inc * static_cast<double>(kBlock),
                              twoPi);
            plugin.testRun(ip, op, kBlock, ev, nEv, nullptr, 0, &nOut);
            for (int i = 0; i < kBlock; ++i) {
                const float y = outL[static_cast<size_t>(i)];
                if (!std::isfinite(y))
                    finiteOut = false;
                peakOut = std::max(peakOut, std::fabs(y));
            }
            PL_UiState st {};
            if (plugin.telemetry().getUi(st))
                lastUi = st;
        };

        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf11 chord hold");

        for (int b = 0; b < 60; ++b)
            renderBlock(nullptr, 0);

        /* C3/E3/G3 -> held C major. */
        {
            MidiEvent ev[3];
            noteEvent(ev[0], 48, true);
            noteEvent(ev[1], 52, true);
            noteEvent(ev[2], 55, true);
            renderBlock(ev, 3);
        }
        for (int b = 0; b < 40; ++b)
            renderBlock(nullptr, 0);
        {
            MidiEvent ev[3];
            noteEvent(ev[0], 48, false);
            noteEvent(ev[1], 52, false);
            noteEvent(ev[2], 55, false);
            renderBlock(ev, 3);
        }
        for (int b = 0; b < 40; ++b)
            renderBlock(nullptr, 0);

        pl_rt_guard_exit();
        plugin.telemetry().getUi(lastUi);
        check(lastUi.chordRootPc == 0 && lastUi.chordQuality == PL_CHORD_MAJ
                  && lastUi.chordHeld == 1,
              "C-Dur gehalten vor dem Neustart");
        printRtViolations();
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse beim Aufbau (DPF11)");

        /* Engine + Pitch-Sync Window change, then a full host
         * deactivate()->activate() cycle via testPrepare (release+prepare). */
        plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 2.0f);    // PSYNC
        plugin.testSetParameter(PL_PARAM_PSYNC_WINDOW_MS, 80.0f);
        for (int i = 0; i < 4; ++i)
            plugin.testService();

        plugin.testPrepare(48000.0, kBlock);

        PL_UiState afterPrep {};
        plugin.telemetry().getUi(afterPrep);
        check(afterPrep.chordRootPc == 0
                  && afterPrep.chordQuality == PL_CHORD_MAJ
                  && afterPrep.chordHeld == 1,
              "gehaltener Akkord sofort nach release()+prepare() intakt");

        for (int i = 0; i < 4; ++i)
            plugin.testService();
        finiteOut = true;
        peakOut = 0.0f;

        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf11 chord hold restart");
        for (int b = 0; b < 40; ++b)
            renderBlock(nullptr, 0);
        pl_rt_guard_exit();

        plugin.telemetry().getUi(lastUi);
        check(lastUi.chordRootPc == 0 && lastUi.chordQuality == PL_CHORD_MAJ
                  && lastUi.chordHeld == 1,
              "gehaltener Akkord bleibt ueber die Bloecke nach dem Neustart");
        check(finiteOut && peakOut > 1e-4f,
              "Harmoniestimmen liefern nach dem Neustart Ausgang");
        {
            int nonIdle = 0;
            for (int v = 0; v < PL_MAX_VOICES; ++v)
                if (lastUi.voiceState[v] != PL_VOICE_IDLE
                    && lastUi.voiceState[v] != PL_VOICE_PRIMING)
                    ++nonIdle;
            check(nonIdle >= 2, "mindestens zwei Harmony-Stimmen aktiv");
        }
        printRtViolations();
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse nach dem Neustart (DPF11)");

        /* Explicit All-Notes-Off still clears the held chord. */
        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf11 chord hold all-notes-off");
        {
            MidiEvent ev {};
            ev.frame = 0;
            ev.size = 3;
            ev.dataExt = nullptr;
            ev.data[0] = 0xB0;
            ev.data[1] = 123;   // All Notes Off
            ev.data[2] = 0;
            renderBlock(&ev, 1);
        }
        for (int b = 0; b < 6; ++b)
            renderBlock(nullptr, 0);
        pl_rt_guard_exit();
        plugin.telemetry().getUi(lastUi);
        check(lastUi.chordRootPc == -1
                  && lastUi.chordQuality == PL_CHORD_NONE
                  && lastUi.chordHeld == 0,
              "All-Notes-Off loescht den gehaltenen Akkord");
        printRtViolations();
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse beim All-Notes-Off (DPF11)");

        /* Re-establish a held chord, then switch Pitch Mode to Free: the
         * mode change must clear it as well. */
        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf11 chord hold re-establish");
        {
            MidiEvent ev[3];
            noteEvent(ev[0], 48, true);
            noteEvent(ev[1], 52, true);
            noteEvent(ev[2], 55, true);
            renderBlock(ev, 3);
        }
        for (int b = 0; b < 40; ++b)
            renderBlock(nullptr, 0);
        {
            MidiEvent ev[3];
            noteEvent(ev[0], 48, false);
            noteEvent(ev[1], 52, false);
            noteEvent(ev[2], 55, false);
            renderBlock(ev, 3);
        }
        for (int b = 0; b < 40; ++b)
            renderBlock(nullptr, 0);
        pl_rt_guard_exit();
        plugin.telemetry().getUi(lastUi);
        check(lastUi.chordRootPc == 0 && lastUi.chordHeld == 1,
              "C-Dur erneut gehalten vor dem Moduswechsel");
        printRtViolations();
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse beim erneuten Halten (DPF11)");

        plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 0.0f);   // Free
        for (int i = 0; i < 6; ++i)
            plugin.testService();
        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf11 chord mode switch");
        for (int b = 0; b < 10; ++b)
            renderBlock(nullptr, 0);
        pl_rt_guard_exit();
        plugin.telemetry().getUi(lastUi);
        check(lastUi.chordRootPc == -1
                  && lastUi.chordQuality == PL_CHORD_NONE,
              "Moduswechsel zu Free loescht den gehaltenen Akkord");
        printRtViolations();
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse beim Moduswechsel (DPF11)");
    }

    /* ---- Part B: full 64-order NN diag, Classic LPC inactive -------------- */
    {
        PitchLabDpfPlugin plugin;
        plugin.testPrepare(48000.0, kBlock);
        plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 3.0f);   // MIDI_POLY
        plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f);   // WSOLA
        plugin.testSetParameter(PL_PARAM_FORMANT_MODE, 1.0f);   // Preserve
        plugin.testSetParameter(PL_PARAM_FORMANT_MODEL, 0.0f);  // Classic LPC
        plugin.testSetParameter(PL_PARAM_MAX_VOICES, 4.0f);
        plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
        plugin.testSetParameter(PL_PARAM_GLIDE_MS, 0.0f);
        plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, 0.0f);
        for (int i = 0; i < 8; ++i)
            plugin.testService();

        std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
        std::vector<float> outL(kBlock), outR(kBlock, 0.0f);
        const float* ip[2] = { inL.data(), inR.data() };
        float* op[2] = { outL.data(), outR.data() };
        uint32_t nOut = 0;

        const double twoPi = 2.0 * 3.14159265358979323846;
        const double inc = twoPi * 220.0 / 48000.0;   // A3
        double phase = 0.0;

        auto noteEvent = [](MidiEvent& e, int note, bool on) {
            e.frame = 0;
            e.size = 3;
            e.dataExt = nullptr;
            e.data[0] = on ? 0x90 : 0x80;
            e.data[1] = static_cast<uint8_t>(note & 0x7F);
            e.data[2] = on ? 100 : 0;
        };

        auto renderBlock = [&](const MidiEvent* ev, uint32_t nEv) {
            for (int i = 0; i < kBlock; ++i)
                inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                    std::sin(phase + inc * static_cast<double>(i)));
            phase = std::fmod(phase + inc * static_cast<double>(kBlock),
                              twoPi);
            plugin.testRun(ip, op, kBlock, ev, nEv, nullptr, 0, &nOut);
        };

        auto readDiag = [&](float* srcK, float* nnK) {
            float fac = 1.0f;
            std::memset(srcK, 0, sizeof(float) * 64);
            std::memset(nnK, 0, sizeof(float) * 64);
            const int n = plugin.telemetry().getFormantDiag(srcK, nnK, 64,
                                                            &fac);
            return n;
        };

        auto nonZeroCount = [](const float* k, int from, int to) {
            int n = 0;
            for (int i = from; i < to; ++i)
                if (std::fabs(k[i]) > 1.0e-6f)
                    ++n;
            return n;
        };

        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf11 nn classic");

        for (int b = 0; b < 60; ++b)
            renderBlock(nullptr, 0);
        {
            MidiEvent ev[1];
            noteEvent(ev[0], 62, true);   // D4: A3 input -> +5 semitones
            renderBlock(ev, 1);
        }
        for (int b = 0; b < 180; ++b)
            renderBlock(nullptr, 0);
        pl_rt_guard_exit();

        float srcK[64];
        float nnClassic[64];
        const int nClassic = readDiag(srcK, nnClassic);
        const int classicNz = nonZeroCount(nnClassic, 0, 64);
        std::printf("  INFO: Classic LPC n=%d nnNonZero=%d\n",
                    nClassic, classicNz);
        check(nClassic == 64, "Classic LPC liefert 64 Quell-k");
        check(classicNz == 0,
              "Classic LPC: nnK vollstaendig Null (keine NN-Inferenz)");
        printRtViolations();
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse mit Classic LPC (DPF11)");

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
        /* Model 1 = Default. */
        plugin.testSetParameter(PL_PARAM_FORMANT_MODEL, 1.0f);
        for (int i = 0; i < 4; ++i)
            plugin.testService();
        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf11 nn default");
        for (int b = 0; b < 120; ++b)
            renderBlock(nullptr, 0);
        pl_rt_guard_exit();

        float nnDefault[64];
        const int nDefault = readDiag(srcK, nnDefault);
        const int defHighNz = nonZeroCount(nnDefault, 12, 64);
        std::printf("  INFO: Default n=%d nn[12..63]NonZero=%d\n",
                    nDefault, defHighNz);
        check(nDefault == 64, "Default: 64 Quell-k");
        check(defHighNz > 0,
              "Default: nnK[12..63] enthaelt Energie (kein 12-Order-Limit)");
        printRtViolations();
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse mit Default-NN (DPF11)");

        /* Model 2 = Nicolas, then an engine/prepare cycle. The NN diag model
         * must survive prepare() and differ from Default. */
        plugin.testSetParameter(PL_PARAM_FORMANT_MODEL, 2.0f);
        for (int i = 0; i < 4; ++i)
            plugin.testService();
        plugin.testPrepare(48000.0, kBlock);
        for (int i = 0; i < 8; ++i)
            plugin.testService();
        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf11 nn nicolas");
        {
            MidiEvent ev[1];
            noteEvent(ev[0], 62, true);   // note state is reset by prepare
            renderBlock(ev, 1);
        }
        for (int b = 0; b < 120; ++b)
            renderBlock(nullptr, 0);
        pl_rt_guard_exit();

        float nnNicolas[64];
        const int nNicolas = readDiag(srcK, nnNicolas);
        float maxDiff = 0.0f;
        for (int i = 0; i < 64; ++i)
            maxDiff = std::max(maxDiff,
                               std::fabs(nnNicolas[i] - nnDefault[i]));
        std::printf("  INFO: Nicolas n=%d maxDiffVsDefault=%.6f\n",
                    nNicolas, maxDiff);
        check(nNicolas == 64, "Nicolas: 64 Quell-k");
        check(maxDiff > 1.0e-4f,
              "Nicolas-Diagnose nach prepare() weicht von Default ab");
        printRtViolations();
        check(pl_rt_guard_violation_count() == 0,
              "0 RT-Guard-Verstoesse in der NN-Diagnose (DPF11)");
#else
        /* PL_ENABLE_FORMANT_NN=OFF: NN-Modelle fallen auf Classic LPC
         * zurueck (kein NN-Diagnosepfad vorhanden); die NN-spezifischen
         * Erwartungen gelten nur im NN-Build. */
        (void)readDiag;
        (void)nonZeroCount;
#endif
    }
}

// ---------------------------------------------------------------------------
// DPF12 - metadata + UI state roundtrip (WP-81g)
// ---------------------------------------------------------------------------
void testDpf12MetadataAndUiState()
{
    std::printf("DPF12 - Metadaten + UI-State\n");

    PitchLabDpfPlugin plugin;

    check(std::strcmp(plugin.testGetMaker(), "Nicolas Göddel") == 0,
          "getMaker() == 'Nicolas Göddel'");
    check(std::strcmp(plugin.testGetLicense(), "AGPL-3.0-or-later") == 0,
          "getLicense() == 'AGPL-3.0-or-later'");
    check(std::strcmp(plugin.testGetHomePage(),
                      "https://goeddel.net/plugins/pitchlab") == 0,
          "getHomePage() == 'https://goeddel.net/plugins/pitchlab'");

    struct ExpectedState
    {
        const char* key;
        const char* def;
    };
    const ExpectedState expected[9] = {
        { "phaseLockMode", "1" },
        { "schemaVersion", "2" },
        { "uiWidth", "1140" },
        { "uiHeight", "800" },
        { "uiStageTab", "1" },
        { "uiDeckTab", "0" },
        { "uiDeckCollapsed", "0" },
        { "activePreset", "" },
        { "uiPitchZoom", "0" },
    };

    bool keysOk = true;
    for (uint32_t i = 0; i < 9; ++i)
    {
        State s;
        plugin.testInitState(i, s);
        const char* const key = static_cast<const char*>(s.key);
        const char* const def = static_cast<const char*>(s.defaultValue);
        if (key == nullptr || std::strcmp(key, expected[i].key) != 0)
        {
            std::printf("  INFO: initState(%u) key '%s'\n", i,
                        (key != nullptr) ? key : "(null)");
            keysOk = false;
        }
        if (def == nullptr || std::strcmp(def, expected[i].def) != 0)
            keysOk = false;
        if ((s.hints & kStateIsHostReadable) == 0)
            keysOk = false;
        const String curStr(plugin.testGetState(expected[i].key));
        const char* const cur = static_cast<const char*>(curStr);
        if (cur == nullptr || std::strcmp(cur, expected[i].def) != 0)
            keysOk = false;
    }
    check(keysOk, "initState(0..8): 9 hostlesbare Keys mit Defaults");

    State extra;
    plugin.testInitState(9, extra);
    check(static_cast<const char*>(extra.key)[0] == '\0',
          "initState(9) leer (State-Count == 9)");

    State zoomState;
    plugin.testInitState(8, zoomState);
    check(std::strcmp(static_cast<const char*>(zoomState.key),
                      "uiPitchZoom") == 0
              && std::strcmp(static_cast<const char*>(zoomState.label),
                             "UI Pitch Zoom") == 0
              && (zoomState.hints & kStateIsHostReadable) != 0,
          "initState(8): uiPitchZoom, Label und hostlesbar");

    State activeState;
    plugin.testInitState(7, activeState);
    check(std::strcmp(static_cast<const char*>(activeState.key),
                      "activePreset") == 0
              && std::strcmp(static_cast<const char*>(activeState.label),
                             "Active Preset") == 0
              && (activeState.hints & kStateIsHostReadable) != 0,
          "initState(7): activePreset, Label und hostlesbar");

    auto stateIs = [&plugin](const char* key, const char* want) {
        const String curStr(plugin.testGetState(key));
        const char* const cur = static_cast<const char*>(curStr);
        return cur != nullptr && std::strcmp(cur, want) == 0;
    };

    plugin.testSetState("activePreset", "  MIDI Poly Synth  ");
    check(stateIs("activePreset", "MIDI Poly Synth"),
          "setState/getState activePreset Roundtrip (getrimmt)");
    check(plugin.uiActivePreset() == "MIDI Poly Synth",
          "uiActivePreset() spiegelt den aktiven Presetnamen");
    plugin.testSetState("activePreset", "");
    check(stateIs("activePreset", ""),
          "setState activePreset '' setzt den Namen zurueck");
    {
        std::string longName(400, 'X');
        plugin.testSetState("activePreset", longName.c_str());
        check(plugin.uiActivePreset().size() == 255u,
              "activePreset wird auf 255 Zeichen geklemmt");
        plugin.testSetState("activePreset", "");
    }

    plugin.testSetState("uiWidth", "920");
    plugin.testSetState("uiHeight", "700");
    plugin.testSetState("uiStageTab", "2");
    plugin.testSetState("uiDeckTab", "4");
    plugin.testSetState("uiDeckCollapsed", "1");
    check(stateIs("uiWidth", "920") && stateIs("uiHeight", "700")
              && stateIs("uiStageTab", "2") && stateIs("uiDeckTab", "4")
              && stateIs("uiDeckCollapsed", "1"),
          "setState/getState Roundtrip fuer alle 5 UI-Keys");
    check(plugin.uiSavedWidth() == 920 && plugin.uiSavedHeight() == 700
              && plugin.uiSavedStageTab() == 2 && plugin.uiSavedDeckTab() == 4
              && plugin.uiSavedDeckCollapsed() == 1,
          "uiSaved*-Getter spiegeln den gespeicherten Zustand");

    plugin.testSetState("uiWidth", "100");
    check(stateIs("uiWidth", "760"), "uiWidth 100 -> 760 geklemmt");
    plugin.testSetState("uiWidth", "9999");
    check(stateIs("uiWidth", "3840"), "uiWidth 9999 -> 3840 geklemmt");
    plugin.testSetState("uiHeight", "50");
    check(stateIs("uiHeight", "640"), "uiHeight 50 -> 640 geklemmt");
    plugin.testSetState("uiHeight", "5000");
    check(stateIs("uiHeight", "2160"), "uiHeight 5000 -> 2160 geklemmt");
    plugin.testSetState("uiStageTab", "99");
    check(stateIs("uiStageTab", "3"), "uiStageTab 99 -> 3 geklemmt");
    plugin.testSetState("uiDeckTab", "-5");
    check(stateIs("uiDeckTab", "0"), "uiDeckTab -5 -> 0 geklemmt");
    plugin.testSetState("uiDeckTab", "99");
    check(stateIs("uiDeckTab", "7"), "uiDeckTab 99 -> 7 geklemmt (8 Decks)");
    plugin.testSetState("uiDeckCollapsed", "1");
    check(stateIs("uiDeckCollapsed", "1"), "uiDeckCollapsed 1 -> 1");
    plugin.testSetState("uiDeckCollapsed", "7");
    check(stateIs("uiDeckCollapsed", "1"), "uiDeckCollapsed 7 -> 1 geklemmt");

    /* WP-109: piano-roll zoom state roundtrip & clamping. */
    plugin.testSetState("uiPitchZoom", "3");
    check(stateIs("uiPitchZoom", "3") && plugin.uiSavedPitchZoom() == 3,
          "uiPitchZoom 3 -> 3 (Roundtrip + Getter)");
    plugin.testSetState("uiPitchZoom", "-2");
    check(stateIs("uiPitchZoom", "0") && plugin.uiSavedPitchZoom() == 0,
          "uiPitchZoom -2 -> 0 geklemmt (Fit)");
    plugin.testSetState("uiPitchZoom", "99");
    check(stateIs("uiPitchZoom", "5") && plugin.uiSavedPitchZoom() == 5,
          "uiPitchZoom 99 -> 5 geklemmt (Full)");

    /* The parameter contract is appended only at the very end (WP-88 ..). */
    check(PL_PARAM_COUNT == 105, "PL_PARAM_COUNT ist 105 (WP-87a)");
}

// ---------------------------------------------------------------------------
// DPF13 - Voice Humanizing end-to-end (WP-82)
// ---------------------------------------------------------------------------
void testDpf13VoiceHumanizing()
{
    std::printf("DPF13 - Voice-Humanizing (0 %% vs 75 %%)\n");

    constexpr int kBlocks = 240;
    constexpr double kTwoPi = 6.283185307179586;

    auto runCase = [&](float amount, float formantSpread,
                       std::vector<float>& out,
                       PL_UiState& ui, float& maxJump) {
        PitchLabDpfPlugin plugin;
        plugin.testPrepare(48000.0, kBlock);
        plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 5.0f);   // MIDI Chord
        plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f);   // WSOLA
        plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 10.0f); // SATB Choir
        plugin.testSetParameter(PL_PARAM_HARMONY_CHORD_HOLD, 1.0f);
        plugin.testSetParameter(PL_PARAM_MAX_VOICES, 8.0f);
        plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
        plugin.testSetParameter(PL_PARAM_HUMANIZE_AMOUNT, amount);
        plugin.testSetParameter(PL_PARAM_HUMANIZE_TIMING_MS, 18.0f);
        plugin.testSetParameter(PL_PARAM_HUMANIZE_DETUNE_CENTS, 14.0f);
        plugin.testSetParameter(PL_PARAM_HUMANIZE_SCOOP, 60.0f);
        plugin.testSetParameter(PL_PARAM_HUMANIZE_DYNAMICS, 50.0f);
        plugin.testSetParameter(PL_PARAM_HUMANIZE_FORMANT_SPREAD,
                                formantSpread);
        if (formantSpread > 0.01f)
            plugin.testSetParameter(PL_PARAM_FORMANT_MODE, 1.0f); // Preserve
        settle(plugin, 96);

        std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
        std::vector<float> outL(kBlock), outR(kBlock);
        const float* ip[2] = { inL.data(), inR.data() };
        float* op[2] = { outL.data(), outR.data() };
        uint32_t nOut = 0;

        auto noteEvent = [](MidiEvent& e, int note, bool on) {
            e.frame = 0;
            e.size = 3;
            e.dataExt = nullptr;
            e.data[0] = on ? 0x90 : 0x80;
            e.data[1] = static_cast<uint8_t>(note & 0x7F);
            e.data[2] = on ? 100 : 0;
        };

        out.clear();
        out.reserve(static_cast<size_t>(kBlocks) * static_cast<size_t>(kBlock));
        const double inc = kTwoPi * 220.0 / 48000.0;
        double phase = 0.0;
        float prev = 0.0f;
        bool havePrev = false;
        maxJump = 0.0f;

        pl_rt_guard_reset();
        pl_rt_guard_enter((amount > 0.5f) ? "dpf13 humanize"
                                          : "dpf13 bypass");

        for (int b = 0; b < kBlocks; ++b)
        {
            for (int i = 0; i < kBlock; ++i)
                inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                    std::sin(phase + inc * static_cast<double>(i)));
            phase = std::fmod(phase + inc * static_cast<double>(kBlock), kTwoPi);

            MidiEvent ev[4];
            uint32_t nEv = 0;
            if (b == 0)
            {
                /* E7b5 wie DPF9: vier gehaltene Akkordtoene. */
                noteEvent(ev[0], 52, true);
                noteEvent(ev[1], 56, true);
                noteEvent(ev[2], 58, true);
                noteEvent(ev[3], 62, true);
                nEv = 4;
            }

            plugin.testRun(ip, op, kBlock, ev, nEv, nullptr, 0, &nOut);
            for (int i = 0; i < kBlock; ++i)
            {
                const float y = outL[static_cast<size_t>(i)];
                out.push_back(y);
                if (havePrev)
                    maxJump = std::max(maxJump, std::fabs(y - prev));
                prev = y;
                havePrev = true;
            }
        }

        pl_rt_guard_exit();
        printRtViolations();
        check(pl_rt_guard_violation_count() == 0,
              (amount > 0.5f) ? "0 RT-Guard-Verstoesse bei Humanize 75 %"
                              : "0 RT-Guard-Verstoesse bei Humanize 0 %");

        PL_UiState st {};
        if (plugin.telemetry().getUi(st))
            ui = st;
    };

    std::vector<float> outBypass, outHuman, outSpread;
    PL_UiState uiBypass {}, uiHuman {}, uiSpread {};
    float jumpBypass = 0.0f, jumpHuman = 0.0f, jumpSpread = 0.0f;
    runCase(0.0f, 0.0f, outBypass, uiBypass, jumpBypass);
    runCase(75.0f, 0.0f, outHuman, uiHuman, jumpHuman);
    runCase(75.0f, 5.0f, outSpread, uiSpread, jumpSpread);

    check(outBypass.size() == outHuman.size(),
          "gleiche Renderlaenge fuer 0 % und 75 %");

    bool bypassTelemetryZero = true;
    for (int v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
    {
        if (uiBypass.voiceHumDelayMs[v] != 0.0f
            || uiBypass.voiceHumCents[v] != 0.0f
            || uiBypass.voiceHumFormantPct[v] != 0.0f
            || uiBypass.voiceHumGain[v] != 1.0f)
            bypassTelemetryZero = false;
    }
    check(bypassTelemetryZero,
          "Humanize 0 %: voiceHumCents/DelayMs/FormantPct/Gain Bypass");

    /* WP-98: Formant-Spread-Telemetrie auf aktiven Stimmen. */
    int formantVoices = 0;
    for (int v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
    {
        const int state = uiSpread.voiceState[v];
        if (state == PL_VOICE_IDLE || state == PL_VOICE_PRIMING)
            continue;
        if (std::fabs(uiSpread.voiceHumFormantPct[v]) > 0.05f)
            ++formantVoices;
    }
    check(formantVoices >= 2,
          "Formant-Spread-Telemetrie auf mehreren Stimmen ungleich 0");
    check(jumpSpread < 0.25f,
          "Formant Spread: klickfreier Ausgang (max. Sample-Sprung)");

    int active = 0, delayVoices = 0, centVoices = 0, gainVoices = 0;
    for (int v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
    {
        const int state = uiHuman.voiceState[v];
        if (state == PL_VOICE_IDLE || state == PL_VOICE_PRIMING)
            continue;
        ++active;
        if (std::fabs(uiHuman.voiceHumDelayMs[v]) > 0.05f)
            ++delayVoices;
        if (std::fabs(uiHuman.voiceHumCents[v]) > 0.01f)
            ++centVoices;
        if (std::fabs(uiHuman.voiceHumGain[v] - 1.0f) > 0.005f)
            ++gainVoices;
    }
    std::printf("  INFO: active=%d delayVoices=%d centVoices=%d "
                "gainVoices=%d maxJump=%.5f\n", active, delayVoices,
                centVoices, gainVoices, static_cast<double>(jumpHuman));
    check(active >= 2, "mindestens 2 klingende Stimmen (DPF13)");
    check(delayVoices >= 2,
          "Mikro-Timing-Telemetrie auf mehreren Stimmen ungleich 0");
    check(centVoices >= 2,
          "Drift-/Scoop-Telemetrie auf mehreren Stimmen ungleich 0");
    check(gainVoices >= 2,
          "Voice-Dynamics-Gain-Telemetrie auf mehreren Stimmen ungleich 1");

    double diffSq = 0.0;
    bool finite = true;
    const size_t n = std::min(outBypass.size(), outHuman.size());
    for (size_t i = 0; i < n; ++i)
    {
        const double d = static_cast<double>(outHuman[i]) - outBypass[i];
        diffSq += d * d;
        if (!std::isfinite(outHuman[i]))
            finite = false;
    }
    const double diffRms = (n > 0) ? std::sqrt(diffSq / static_cast<double>(n))
                                   : 0.0;
    std::printf("  INFO: diffRms=%.6f\n", diffRms);
    check(finite, "humanisierter Ausgang endlich (DPF13)");
    check(diffRms > 1.0e-4, "Humanize 75 % klingt anders als 0 %");
    check(jumpHuman < 0.25f, "klickfreier Ausgang (max. Sample-Sprung)");
}

// ---------------------------------------------------------------------------
// DPF14 - Voice Unison end-to-end (WP-100)
// ---------------------------------------------------------------------------
void testDpf14VoiceUnison()
{
    std::printf("DPF14 - Voice Unison (WP-100)\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 3.0f);  // MIDI_POLY
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 8.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    plugin.testSetParameter(PL_PARAM_FORMANT_MODE, 0.0f);
    plugin.testSetParameter(PL_PARAM_VOICE_UNISON, 3.0f);  // 4x
    settle(plugin, 96);

    std::vector<float> inL(kBlock, 0.0f), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock, 0.0f), outR(kBlock, 0.0f);
    const float* ip[2] = { inL.data(), inR.data() };
    float* op[2] = { outL.data(), outR.data() };
    uint32_t nOut = 0;
    const double twoPi = 6.28318530717958647692;
    const double inc = twoPi * 220.0 / 48000.0;
    double phase = 0.0;

    auto run = [&](int blocks, MidiEvent* ev, uint32_t nEv) {
        for (int b = 0; b < blocks; ++b)
        {
            for (int i = 0; i < kBlock; ++i)
                inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                    std::sin(phase + inc * static_cast<double>(i)));
            phase = std::fmod(phase + inc * static_cast<double>(kBlock),
                              twoPi);
            plugin.testRun(ip, op, kBlock, (b == 0) ? ev : nullptr,
                           (b == 0) ? nEv : 0u, nullptr, 0, &nOut);
        }
    };

    MidiEvent on {};
    on.frame = 0; on.size = 3; on.dataExt = nullptr;
    on.data[0] = 0x90; on.data[1] = 60; on.data[2] = 100;
    run(60, &on, 1);

    PL_UiState st {};
    plugin.telemetry().getUi(st);
    check(st.activeVoices >= 4, "MIDI Poly 4x startet >= 4 Stimmen (WP-100)");

    /* Live auf Off (1x): Kopien blenden aus, eine Stimme bleibt. */
    plugin.testSetParameter(PL_PARAM_VOICE_UNISON, 0.0f);
    run(80, nullptr, 0);
    plugin.telemetry().getUi(st);
    check(st.activeVoices <= 1, "Off (1x) reduziert auf eine Stimme");

    MidiEvent off {};
    off.frame = 0; off.size = 3; off.dataExt = nullptr;
    off.data[0] = 0x80; off.data[1] = 60; off.data[2] = 0;
    run(160, &off, 1);
    plugin.telemetry().getUi(st);
    check(st.activeVoices == 0, "Note-Off raeumt alle Stimmen (WP-100)");

    /* MIDI Mono 4x. */
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 2.0f);  // MIDI_MONO
    plugin.testSetParameter(PL_PARAM_VOICE_UNISON, 3.0f);  // 4x
    settle(plugin, 96);
    run(60, &on, 1);
    plugin.telemetry().getUi(st);
    check(st.activeVoices >= 4, "MIDI Mono 4x startet >= 4 Stimmen (WP-100)");
}

// ---------------------------------------------------------------------------
// DPF15 - Paket A: PDC, In-Place-Analyse, Stereo-Peak, NaN-Parameter
// ---------------------------------------------------------------------------
void testDpf15PackageA()
{
    std::printf("DPF15 - Paket A (PDC, In-Place, Stereo-Peak, NaN)\n");

    /* A1: Start-PDC direkt nach prepare (ohne run) und nach Swaps. */
    {
        PitchLabDpfPlugin plugin;
        plugin.testPrepare(48000.0, kBlock);
        const uint32_t core0 =
            static_cast<uint32_t>(plugin.testCoreLatency());
        check(core0 > 0u && plugin.testHostLatency() == core0,
              "A1 PDC: testHostLatency == testCoreLatency nach testPrepare");

        plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 3.0f);  // MIDI_POLY
        plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f);  // WSOLA
        for (int i = 0; i < 4; ++i)
            plugin.testService();
        settle(plugin, 4);
        check(plugin.testHostLatency()
                  == static_cast<uint32_t>(plugin.testCoreLatency()),
              "A1 PDC: Host-Latenz nach Motor-Swap + testService/testRun");

        plugin.testSetParameter(PL_PARAM_BEATBOX_BYPASS, 1.0f);
        for (int i = 0; i < 4; ++i)
            plugin.testService();
        settle(plugin, 4);
        check(plugin.testHostLatency()
                  == static_cast<uint32_t>(plugin.testCoreLatency()),
              "A1 PDC: Host-Latenz nach Beatbox-Swap + testService/testRun");
    }

    /* A3: In-Place-Puffer (inputs[0] == outputs[0]) duerfen den Input-Ring
     * nicht mit dem Ausgang ueberschreiben. */
    {
        PitchLabDpfPlugin plugin;
        plugin.testPrepare(48000.0, kBlock);
        plugin.telemetry().setUiVisible(true);
        plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 0.0f);
        plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, 7.0f);
        plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
        for (int i = 0; i < 4; ++i)
            plugin.testService();

        const int blocks = 4;
        std::vector<float> inHist(static_cast<size_t>(blocks * kBlock));
        std::vector<float> outHist(static_cast<size_t>(blocks * kBlock));
        std::vector<float> bufL(kBlock, 0.0f), bufR(kBlock, 0.0f);
        const float* ip[2] = { bufL.data(), bufR.data() };
        float* op[2] = { bufL.data(), bufR.data() };
        uint32_t nOut = 0;
        const double twoPi = 6.28318530717958647692;
        const double inc = twoPi * 220.0 / 48000.0;
        for (int b = 0; b < blocks; ++b)
        {
            for (int i = 0; i < kBlock; ++i)
            {
                bufL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                    std::sin(inc * static_cast<double>(b * kBlock + i)));
                bufR[static_cast<size_t>(i)] = 0.0f;
                inHist[static_cast<size_t>(b * kBlock + i)] =
                    bufL[static_cast<size_t>(i)];
            }
            plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
            for (int i = 0; i < kBlock; ++i)
                outHist[static_cast<size_t>(b * kBlock + i)] =
                    bufL[static_cast<size_t>(i)];
        }

        std::vector<float> dstIn(kBlock, 0.0f), dstOut(kBlock, 0.0f);
        const uint32_t got = plugin.telemetry().copyRecent(
            dstIn.data(), dstOut.data(), kBlock, kBlock);
        bool inOk = (got == static_cast<uint32_t>(kBlock));
        bool outOk = inOk;
        bool differs = false;
        const size_t base = static_cast<size_t>(2 * kBlock);
        for (size_t i = 0; i < dstIn.size(); ++i)
        {
            if (inOk && dstIn[i] != inHist[base + i])
                inOk = false;
            if (outOk && dstOut[i] != outHist[base + i])
                outOk = false;
            if (std::fabs(dstOut[i] - dstIn[i]) > 1.0e-6f)
                differs = true;
        }
        check(inOk, "A3 In-Place: Input-Ring enthaelt Original-Eingang");
        check(outOk && differs,
              "A3 In-Place: Output-Ring enthaelt verarbeiteten Ausgang");
    }

    /* A3: Stereo-Out-Meter trennt L und R. Der Kern ist mono-intern; echte
     * Kanal-Unterschiede entstehen ueber Voice-Panning (Spread) mit zwei
     * Noten unterschiedlicher Velocity (Velocity-Depth). */
    {
        PitchLabDpfPlugin plugin;
        plugin.testPrepare(48000.0, kBlock);
        plugin.telemetry().setUiVisible(true);
        plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 3.0f);  // MIDI_POLY
        plugin.testSetParameter(PL_PARAM_MAX_VOICES, 4.0f);
        plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
        plugin.testSetParameter(PL_PARAM_SPREAD, 100.0f);
        plugin.testSetParameter(PL_PARAM_VELOCITY_DEPTH, 100.0f);
        plugin.testSetParameter(PL_PARAM_GLIDE_MS, 0.0f);
        for (int i = 0; i < 8; ++i)
            plugin.testService();

        std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
        std::vector<float> outL(kBlock), outR(kBlock);
        const float* ip[2] = { inL.data(), inR.data() };
        float* op[2] = { outL.data(), outR.data() };
        uint32_t nOut = 0;
        const double twoPi = 6.28318530717958647692;
        const double inc = twoPi * 220.0 / 48000.0;
        double phase = 0.0;

        MidiEvent on[2] {};
        on[0].frame = 0; on[0].size = 3; on[0].dataExt = nullptr;
        on[0].data[0] = 0x90; on[0].data[1] = 48; on[0].data[2] = 127;
        on[1].frame = 0; on[1].size = 3; on[1].dataExt = nullptr;
        on[1].data[0] = 0x90; on[1].data[1] = 72; on[1].data[2] = 30;

        for (int b = 0; b < 80; ++b)
        {
            for (int i = 0; i < kBlock; ++i)
                inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                    std::sin(phase + inc * static_cast<double>(i)));
            phase = std::fmod(phase + inc * static_cast<double>(kBlock),
                              twoPi);
            plugin.testRun(ip, op, kBlock, (b == 0) ? on : nullptr,
                           (b == 0) ? 2u : 0u, nullptr, 0, &nOut);
        }
        const float peakL = plugin.telemetry().getPeakOutL();
        const float peakR = plugin.telemetry().getPeakOutR();
        check(peakL > 0.01f && peakR > 0.001f && peakL > 2.0f * peakR,
              "A3 Stereo-Peak: getPeakOutL/R spiegeln L und R getrennt");
    }

    /* A5: NaN-Parameter fallen auf den Deskriptor-Default, Audio bleibt
     * endlich. */
    {
        PitchLabDpfPlugin plugin;
        const PL_ParamDesc* const dSemi =
            pl_params_at(PL_PARAM_PITCH_SEMITONES);
        const PL_ParamDesc* const dWet = pl_params_at(PL_PARAM_DRY_WET);
        const float bad = std::nanf("");
        plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, bad);
        plugin.testSetParameter(PL_PARAM_DRY_WET, bad);
        check(dSemi != nullptr && dWet != nullptr
                  && std::isfinite(
                      plugin.testGetParameter(PL_PARAM_PITCH_SEMITONES))
                  && near(plugin.testGetParameter(PL_PARAM_PITCH_SEMITONES),
                          static_cast<float>(dSemi->def))
                  && std::isfinite(plugin.testGetParameter(PL_PARAM_DRY_WET))
                  && near(plugin.testGetParameter(PL_PARAM_DRY_WET),
                          static_cast<float>(dWet->def)),
              "A5 NaN-Parameter: zurueck auf Deskriptor-Default");

        plugin.testPrepare(48000.0, kBlock);
        for (int i = 0; i < 4; ++i)
            plugin.testService();

        std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
        std::vector<float> outL(kBlock), outR(kBlock, 0.0f);
        const float* ip[2] = { inL.data(), inR.data() };
        float* op[2] = { outL.data(), outR.data() };
        uint32_t nOut = 0;
        const double twoPi = 6.28318530717958647692;
        const double inc = twoPi * 220.0 / 48000.0;
        double phase = 0.0;
        bool finite = true;
        for (int b = 0; b < 60; ++b)
        {
            for (int i = 0; i < kBlock; ++i)
                inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                    std::sin(phase + inc * static_cast<double>(i)));
            phase = std::fmod(phase + inc * static_cast<double>(kBlock),
                              twoPi);
            plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
            for (int i = 0; i < kBlock; ++i)
                if (!std::isfinite(outL[static_cast<size_t>(i)]))
                    finite = false;
        }
        check(finite, "A5 NaN-Parameter: Ausgang bleibt endlich");
    }
}

// ---------------------------------------------------------------------------
// DPF16 - Multi-Thread-Stresstest (B7): Audio + Service + UI gleichzeitig
// ---------------------------------------------------------------------------

void testDpf16ThreadStress()
{
    std::printf("DPF16 - Multi-Thread-Stress (Audio/Service/UI)\n");

    const bool stress = (std::getenv("PL_RACE_STRESS") != nullptr
                         && std::getenv("PL_RACE_STRESS")[0] == '1');
    const int audioIters   = stress ? 600 : 120;
    const int serviceIters = stress ? 600 : 120;
    const int uiIters      = stress ? 900 : 180;

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    plugin.telemetry().setUiVisible(true);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 3.0f);  // MIDI_POLY
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 4.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    for (int i = 0; i < 8; ++i)
        plugin.testService();

    std::atomic<bool> go{false};
    std::atomic<bool> failed{false};

    std::thread audio([&] {
        std::vector<float> inL(kBlock, 0.0f), inR(kBlock, 0.0f);
        std::vector<float> outL(kBlock, 0.0f), outR(kBlock, 0.0f);
        const float* ip[2] = { inL.data(), inR.data() };
        float* op[2] = { outL.data(), outR.data() };
        const double twoPi = 6.28318530717958647692;
        const double inc = twoPi * 220.0 / 48000.0;
        double phase = 0.0;
        uint32_t nOut = 0;
        MidiEvent on {};
        on.frame = 0; on.size = 3; on.dataExt = nullptr;
        on.data[0] = 0x90; on.data[1] = 60; on.data[2] = 100;
        while (!go.load(std::memory_order_acquire)) {}
        for (int b = 0; b < audioIters; ++b)
        {
            for (int i = 0; i < kBlock; ++i)
                inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                    std::sin(phase + inc * static_cast<double>(i)));
            phase = std::fmod(phase + inc * static_cast<double>(kBlock),
                              twoPi);
            plugin.testRun(ip, op, kBlock, (b % 16 == 0) ? &on : nullptr,
                           (b % 16 == 0) ? 1u : 0u, nullptr, 0, &nOut);
            for (int i = 0; i < kBlock; ++i)
                if (!std::isfinite(outL[static_cast<size_t>(i)])
                    || !std::isfinite(outR[static_cast<size_t>(i)]))
                    failed.store(true, std::memory_order_relaxed);
        }
    });

    std::thread service([&] {
        while (!go.load(std::memory_order_acquire)) {}
        for (int i = 0; i < serviceIters; ++i)
        {
            if ((i % 3) == 0)
            {
                plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR,
                                        static_cast<float>(i % 5));
                plugin.testSetParameter(PL_PARAM_FFT_SIZE,
                                        static_cast<float>((i / 3) % 4));
                plugin.testSetParameter(PL_PARAM_FORMANT_LOOKAHEAD,
                                        static_cast<float>((i / 3) & 1));
                plugin.testSetParameter(PL_PARAM_BEATBOX_BYPASS,
                                        static_cast<float>((i / 3) & 1));
            }
            if ((i % 5) == 0)
                plugin.testSetParameter(PL_PARAM_PITCH_SOURCE,
                                        static_cast<float>(i % 7));
            if ((i % 7) == 0)
                plugin.testSetParameter(PL_PARAM_DRY_WET,
                                        static_cast<float>((i * 13) % 101));
            plugin.testService();
        }
    });

    std::thread ui([&] {
        std::vector<float> dstIn(kBlock, 0.0f), dstOut(kBlock, 0.0f);
        float srcK[64], nnK[64];
        while (!go.load(std::memory_order_acquire)) {}
        for (int i = 0; i < uiIters; ++i)
        {
            PL_UiState st {};
            plugin.telemetry().getUi(st);
            (void)plugin.telemetry().copyRecent(dstIn.data(), dstOut.data(),
                                                kBlock, kBlock);
            float fac = 1.0f;
            std::memset(nnK, 0, sizeof(nnK));
            (void)plugin.telemetry().getFormantDiag(srcK, nnK, 64, &fac);
            if (!std::isfinite(fac)
                || !(plugin.uiSampleRate() > 0.0))
                failed.store(true, std::memory_order_relaxed);
            (void)plugin.uiReportedLatency();
            (void)plugin.telemetry().writePosition();
        }
    });

    go.store(true, std::memory_order_release);
    audio.join();
    service.join();
    ui.join();

    check(!failed.load(std::memory_order_relaxed),
          "A/S/UI-Stress: keine NaN/Inf, alle Leser konsistent");
}

// ---------------------------------------------------------------------------
// DPF17 - Audit D2: >64 MIDI events in one slice -> core priority + dropped
// ---------------------------------------------------------------------------

void testDpf17MidiOverflow()
{
    std::printf("DPF17 - MIDI-In Overflow (>64 Events, Note-Off-Prioritaet)\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 3.0f);  // MIDI_POLY
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 8.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    plugin.testSetParameter(PL_PARAM_GLIDE_MS, 0.0f);
    for (int i = 0; i < 8; ++i)
        plugin.testService();

    std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock), outR(kBlock);
    const float* ip[2] = { inL.data(), inR.data() };
    float* op[2] = { outL.data(), outR.data() };
    const double twoPi = 6.28318530717958647692;
    const double inc = twoPi * 220.0 / 48000.0;
    double phase = 0.0;
    auto fillInput = [&]() {
        for (int i = 0; i < kBlock; ++i)
            inL[static_cast<size_t>(i)] = 0.30f * static_cast<float>(
                std::sin(phase + inc * static_cast<double>(i)));
        phase = std::fmod(phase + inc * static_cast<double>(kBlock), twoPi);
    };
    uint32_t nOut = 0;

    /* Start 10 sounding notes so the incoming Note-Offs have work to do. */
    MidiEvent ons[10];
    std::memset(ons, 0, sizeof(ons));
    for (int i = 0; i < 10; ++i)
    {
        ons[i].frame = 0;
        ons[i].size = 3;
        ons[i].dataExt = nullptr;
        ons[i].data[0] = 0x90;
        ons[i].data[1] = static_cast<uint8_t>(60 + i);
        ons[i].data[2] = 110;
    }
    fillInput();
    plugin.testRun(ip, op, kBlock, ons, 10, nullptr, 0, &nOut);
    for (int b = 0; b < 120; ++b)
    {
        fillInput();
        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
    }
    {
        PL_UiState st {};
        check(plugin.telemetry().getUi(st) && st.activeVoices > 0,
              "DPF17a: 10 Noten klingen vor dem Overflow");
    }

    /* 96 events in one slice: 86 Pitch-Bends + 10 Note-Offs. */
    MidiEvent ev[96];
    std::memset(ev, 0, sizeof(ev));
    for (int i = 0; i < 86; ++i)
    {
        ev[i].frame = static_cast<uint32_t>((i * 2) % static_cast<int>(kBlock));
        ev[i].size = 3;
        ev[i].dataExt = nullptr;
        ev[i].data[0] = 0xE0;
        ev[i].data[1] = 0x00;
        ev[i].data[2] = 0x40;
    }
    for (int j = 0; j < 10; ++j)
    {
        MidiEvent& e = ev[86 + j];
        e.frame = static_cast<uint32_t>((j * 10) % static_cast<int>(kBlock));
        e.size = 3;
        e.dataExt = nullptr;
        e.data[0] = 0x80;
        e.data[1] = static_cast<uint8_t>(60 + j);
        e.data[2] = 0;
    }
    fillInput();
    plugin.testRun(ip, op, kBlock, ev, 96, nullptr, 0, &nOut);

    PL_Instance* const inst = plugin.telemetry().instance();
    const unsigned long long dropped = (inst != nullptr)
        ? pl_instance_dropped_events(inst, PL_EVENT_MIDI_IN) : 0ull;
    check(inst != nullptr && dropped > 0ull,
          "DPF17b: pl_instance_dropped_events(PL_EVENT_MIDI_IN) > 0");

    for (int b = 0; b < 120; ++b)
    {
        fillInput();
        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
    }
    {
        PL_UiState st {};
        plugin.telemetry().getUi(st);
        check(st.activeVoices == 0,
              "DPF17c: Note-Offs verarbeitet, keine haengenden Noten");
    }
}

// ---------------------------------------------------------------------------
// DPF18 - Audit E / P1.5: single core rebuild on DPF startup
// ---------------------------------------------------------------------------
void testDpf18SingleStartupRebuild()
{
    std::printf("DPF18 - Single-Rebuild Startup (P1.5)\n");

    PitchLabDpfPlugin plugin;

    /* Host boot order: sampleRateChanged -> bufferSizeChanged -> activate.
     * Only activate() may build the core (1x instead of the old 3x). */
    plugin.testSampleRateChanged(48000.0);
    plugin.testBufferSizeChanged(512);
    plugin.testActivate();
    check(plugin.testPrepareCount() == 1u,
          "DPF18a: Startsequenz baut den Kern genau einmal (statt 3x)");
    check(plugin.testHostLatency() > 0u,
          "DPF18a: gemeldete Host-Latenz > 0 nach activate");

    /* Active sample-rate change rebuilds once; repeating the same rate does not. */
    plugin.testSampleRateChanged(96000.0);
    check(plugin.testPrepareCount() == 2u,
          "DPF18b: sampleRateChanged(96000) aktiv => zweiter Build");
    plugin.testSampleRateChanged(96000.0);
    check(plugin.testPrepareCount() == 2u,
          "DPF18c: gleiche Samplerate erneut => kein redundanter Build");

    /* Inactive buffer-size change is only stored, never built. */
    plugin.testDeactivate();
    plugin.testBufferSizeChanged(256);
    check(plugin.testPrepareCount() == 2u,
          "DPF18d: deaktiviert + bufferSizeChanged => kein Build");
}

// ---------------------------------------------------------------------------
// DPF19 - WP-120: Mono Main + Sidechain Aux-Bus (Input 2)
// ---------------------------------------------------------------------------
void testDpf19SidechainAudioPorts()
{
    std::printf("DPF19 - Mono Main + Sidechain Aux-Bus\n");

    PitchLabDpfPlugin plugin;

    AudioPort in0;
    plugin.testInitAudioPort(true, 0, in0);
    check(in0.groupId == kPortGroupMono && (in0.hints & kAudioPortIsSidechain) == 0 &&
              std::strcmp(static_cast<const char*>(in0.symbol), "input_1") == 0,
          "DPF19a: Input 0 = Mono Main (input_1)");

    AudioPort in1;
    plugin.testInitAudioPort(true, 1, in1);
    check(in1.groupId == kPortGroupNone && (in1.hints & kAudioPortIsSidechain) != 0 &&
              std::strcmp(static_cast<const char*>(in1.name), "Sidechain") == 0 &&
              std::strcmp(static_cast<const char*>(in1.symbol), "input_2") == 0,
          "DPF19b: Input 1 = Sidechain Aux-Bus (input_2)");

    AudioPort out0, out1;
    plugin.testInitAudioPort(false, 0, out0);
    plugin.testInitAudioPort(false, 1, out1);
    check((out0.hints & kAudioPortIsSidechain) == 0 && (out1.hints & kAudioPortIsSidechain) == 0 &&
              std::strcmp(static_cast<const char*>(out0.symbol), "output_1") == 0 &&
              std::strcmp(static_cast<const char*>(out1.symbol), "output_2") == 0,
          "DPF19c: Outputs unveraendert (output_1/output_2)");

    /* Unconnected VST3 aux bus (nullptr) must be bit-identical to a connected
     * zero buffer in both Free and Sidechain pitch modes. */
    const double twoPi = 6.28318530717958647692;
    const double inc = twoPi * 220.0 / 48000.0;
    const int blocks = 24;
    std::vector<float> inL(static_cast<size_t>(blocks * kBlock));
    for (int i = 0; i < blocks * kBlock; ++i)
        inL[static_cast<size_t>(i)] =
            0.30f * static_cast<float>(std::sin(inc * static_cast<double>(i)));

    const int modes[2] = {0, 1}; /* Free, Sidechain */
    for (int m = 0; m < 2; ++m) {
        PitchLabDpfPlugin a, b;
        a.testPrepare(48000.0, kBlock);
        b.testPrepare(48000.0, kBlock);
        a.testSetParameter(PL_PARAM_PITCH_SOURCE, static_cast<float>(modes[m]));
        b.testSetParameter(PL_PARAM_PITCH_SOURCE, static_cast<float>(modes[m]));
        a.testSetParameter(PL_PARAM_PITCH_SEMITONES, 7.0f);
        b.testSetParameter(PL_PARAM_PITCH_SEMITONES, 7.0f);
        a.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
        b.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
        for (int s = 0; s < 8; ++s) {
            a.testService();
            b.testService();
        }

        std::vector<float> zeros(static_cast<size_t>(kBlock), 0.0f);
        std::vector<float> outAL(static_cast<size_t>(kBlock));
        std::vector<float> outAR(static_cast<size_t>(kBlock));
        std::vector<float> outBL(static_cast<size_t>(kBlock));
        std::vector<float> outBR(static_cast<size_t>(kBlock));
        const float* ipA[2] = {nullptr, nullptr};
        const float* ipB[2] = {nullptr, zeros.data()};
        float* opA[2] = {outAL.data(), outAR.data()};
        float* opB[2] = {outBL.data(), outBR.data()};
        uint32_t nOut = 0;
        bool allFinite = true;
        bool identical = true;

        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf19 sidechain");
        for (int blk = 0; blk < blocks; ++blk) {
            const float* const inBlock = &inL[static_cast<size_t>(blk * kBlock)];
            ipA[0] = inBlock;
            ipB[0] = inBlock;
            a.testRun(ipA, opA, kBlock, nullptr, 0, nullptr, 0, &nOut);
            b.testRun(ipB, opB, kBlock, nullptr, 0, nullptr, 0, &nOut);
            if (std::memcmp(outAL.data(), outBL.data(),
                            sizeof(float) * static_cast<size_t>(kBlock)) != 0 ||
                std::memcmp(outAR.data(), outBR.data(),
                            sizeof(float) * static_cast<size_t>(kBlock)) != 0)
                identical = false;
            for (int i = 0; i < kBlock; ++i) {
                if (!std::isfinite(outAL[static_cast<size_t>(i)]) ||
                    !std::isfinite(outAR[static_cast<size_t>(i)]))
                    allFinite = false;
            }
        }
        pl_rt_guard_exit();

        check(identical, (m == 0)
                             ? "DPF19d: Input2 nullptr == zero buffer, bit-identisch (Free)"
                             : "DPF19e: Input2 nullptr == zero buffer, bit-identisch (Sidechain)");
        check(allFinite, "DPF19: Ausgang endlich (kein NaN/Inf)");
        check(pl_rt_guard_violation_count() == 0, "DPF19: 0 RT-Guard-Verstoesse");
    }
}

// ---------------------------------------------------------------------------
// DPF20 - WP-120: Offline-Bounce-Detektor + Bit-Identitaet
// ---------------------------------------------------------------------------
void testDpf20OfflineBounce()
{
    std::printf("DPF20 - Offline-Bounce-Detektor + Bit-Identitaet\n");

    const double sr = 48000.0;
    const uint32_t block = 512u;
    const int64_t dtRealNs = 10666667LL; /* 512 / 48000 s */
    const int64_t dtBounceNs = 1066667LL; /* 10x realtime */

    std::vector<float> in(block);
    for (uint32_t i = 0; i < block; ++i)
        in[i] = 0.30f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 220.0 *
                                                    static_cast<double>(i) / 48000.0));

    auto runOne = [&](PitchLabDpfPlugin& p, const float* src, float* outL, float* outR,
                      int64_t nowNs) {
        const float* ip[2] = {src, src};
        float* op[2] = {outL, outR};
        uint32_t nOut = 0;
        p.testRunAt(ip, op, block, nullptr, 0, nullptr, 0, &nOut, nowNs);
    };

    /* DPF20a: realtime 1.0x cadence never trips the detector. */
    {
        PitchLabDpfPlugin p;
        p.testPrepare(sr, block);
        p.telemetry().setUiVisible(true);
        std::vector<float> outL(block), outR(block);
        int64_t t = 0;
        bool ever = false;
        for (int b = 0; b < 200; ++b) {
            t += dtRealNs;
            runOne(p, in.data(), outL.data(), outR.data(), t);
            if (p.telemetry().isOfflineBounce(t)) ever = true;
        }
        check(!ever, "DPF20a: Realtime 1.0x (200 Bloecke) bleibt offline == false");
    }

    /* DPF20b: live PipeWire/JACK jitter + 3-block catch-up burst. */
    {
        PitchLabDpfPlugin p;
        p.testPrepare(sr, block);
        p.telemetry().setUiVisible(true);
        std::vector<float> outL(block), outR(block);
        int64_t t = 0;
        bool ever = false;
        for (int b = 0; b < 200; ++b) {
            int64_t dt;
            if (b >= 80 && b < 83)
                dt = 500000LL; /* 3-block burst 0.5 ms */
            else
                dt = ((b & 1) == 0) ? 200000LL : 21133333LL;
            t += dt;
            runOne(p, in.data(), outL.data(), outR.data(), t);
            if (p.telemetry().isOfflineBounce(t)) ever = true;
        }
        check(!ever, "DPF20b: Jitter (0.2/21.133 ms) + Burst bleibt online");
    }

    /* DPF20c: 10x realtime bounce detection + paused ring writes. */
    {
        PitchLabDpfPlugin p;
        p.testPrepare(sr, block);
        p.telemetry().setUiVisible(true);
        std::vector<float> outL(block), outR(block);
        int64_t t = 0;
        int firstOffline = -1;
        uint64_t wpAtDetection = 0;
        bool sawOffline = false;
        for (int b = 0; b < 24; ++b) {
            t += dtBounceNs;
            runOne(p, in.data(), outL.data(), outR.data(), t);
            const bool off = p.telemetry().isOfflineBounce(t);
            if (off && !sawOffline) {
                sawOffline = true;
                firstOffline = b;
                wpAtDetection = p.telemetry().writePosition();
            }
        }
        check(sawOffline && firstOffline >= 8 && firstOffline <= 17,
              "DPF20c: 10x Bounce erkannt innerhalb 2 Fenster (~16 Bloecke)");
        check(sawOffline && wpAtDetection > 0u && p.telemetry().writePosition() == wpAtDetection,
              "DPF20c: Ring-Schreiben pausiert sobald offline");
        check(p.telemetry().isOfflineBounce(t), "DPF20c: offline am Ende noch aktiv");
    }

    /* DPF20d: audio output during offline bounce is bit-identical to 1.0x. */
    {
        PitchLabDpfPlugin real, bounce;
        auto configure = [&](PitchLabDpfPlugin& p) {
            p.testPrepare(sr, block);
            p.telemetry().setUiVisible(true);
            p.testSetParameter(PL_PARAM_PITCH_SEMITONES, 7.0f);
            p.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
            for (int s = 0; s < 8; ++s)
                p.testService();
        };
        configure(real);
        configure(bounce);

        const int blocks = 24;
        std::vector<float> outAL(static_cast<size_t>(blocks) * block);
        std::vector<float> outAR(static_cast<size_t>(blocks) * block);
        std::vector<float> outBL(static_cast<size_t>(blocks) * block);
        std::vector<float> outBR(static_cast<size_t>(blocks) * block);
        std::vector<float> tmpL(block), tmpR(block);
        int64_t tR = 0;
        int64_t tB = 0;
        bool bounceOffline = false;

        pl_rt_guard_reset();
        pl_rt_guard_enter("dpf20 bit identity");
        for (int b = 0; b < blocks; ++b) {
            const size_t off = static_cast<size_t>(b) * block;
            tR += dtRealNs;
            runOne(real, in.data(), tmpL.data(), tmpR.data(), tR);
            std::memcpy(&outAL[off], tmpL.data(), sizeof(float) * block);
            std::memcpy(&outAR[off], tmpR.data(), sizeof(float) * block);

            tB += dtBounceNs;
            runOne(bounce, in.data(), tmpL.data(), tmpR.data(), tB);
            std::memcpy(&outBL[off], tmpL.data(), sizeof(float) * block);
            std::memcpy(&outBR[off], tmpR.data(), sizeof(float) * block);
            if (bounce.telemetry().isOfflineBounce(tB)) bounceOffline = true;
        }
        pl_rt_guard_exit();

        const size_t totalBytes = static_cast<size_t>(blocks) * block * sizeof(float);
        check(std::memcmp(outAL.data(), outBL.data(), totalBytes) == 0 &&
                  std::memcmp(outAR.data(), outBR.data(), totalBytes) == 0,
              "DPF20d: Offline-Bounce Audio bit-identisch zu Realtime "
              "(memcmp == 0)");
        check(bounceOffline, "DPF20d: Vergleich lief tatsaechlich im Offline-Modus");
        check(pl_rt_guard_violation_count() == 0, "DPF20d: 0 RT-Guard-Verstoesse im Audio-Pfad");
    }

    /* DPF20e: stale timeout clears the overlay after the host stops run(). */
    {
        PitchLabDpfPlugin p;
        p.testPrepare(sr, block);
        p.telemetry().setUiVisible(true);
        std::vector<float> outL(block), outR(block);
        int64_t t = 0;
        for (int b = 0; b < 24; ++b) {
            t += dtBounceNs;
            runOne(p, in.data(), outL.data(), outR.data(), t);
        }
        check(p.telemetry().isOfflineBounce(t), "DPF20e: Bounce aktiv am Ende");
        check(!p.telemetry().isOfflineBounce(t + 400000000LL),
              "DPF20e: +400 ms => Stale-Timeout beendet das Overlay");
    }

    /* DPF20f: return to realtime exits offline and resumes ring writes. */
    {
        PitchLabDpfPlugin p;
        p.testPrepare(sr, block);
        p.telemetry().setUiVisible(true);
        std::vector<float> outL(block), outR(block);
        int64_t t = 0;
        bool offlineAtSwitch = false;
        for (int b = 0; b < 24; ++b) {
            t += dtBounceNs;
            runOne(p, in.data(), outL.data(), outR.data(), t);
            offlineAtSwitch = p.telemetry().isOfflineBounce(t);
        }
        const uint64_t wpAtSwitch = p.telemetry().writePosition();
        bool offlineEnd = true;
        for (int b = 0; b < 12; ++b) {
            t += dtRealNs;
            runOne(p, in.data(), outL.data(), outR.data(), t);
            offlineEnd = p.telemetry().isOfflineBounce(t);
        }
        check(offlineAtSwitch, "DPF20f: offline vor der Rueckkehr");
        check(!offlineEnd, "DPF20f: Rueckkehr auf 1.0x beendet den Offline-Modus");
        check(p.telemetry().writePosition() > wpAtSwitch,
              "DPF20f: Ring schreibt nach Rueckkehr wieder");
    }
}

// ---------------------------------------------------------------------------
// DPF21 - WP-120 T3 Stage 2: X11-Resize-Policy (Bitwig Child-to-Parent Sync)
// ---------------------------------------------------------------------------
void testDpf21X11ResizePolicy()
{
    std::printf("DPF21 - X11-Resize-Policy (Bitwig Child-to-Parent Sync)\n");

    /* DPF21a: Bitwig live drag on a 1:1 embedded host container. */
    {
        DpfX11ResizePolicy policy;

        X11WinGeom g{};
        g.valid = true;
        g.parentIsRoot = false;
        g.childX = 0;
        g.childY = 0;
        g.childW = 1140;
        g.childH = 800;
        g.parentW = 1140;
        g.parentH = 800;

        X11ResizeDecision d = policy.evaluate(g, false);
        check(policy.embeddedConfirmed() && !d.shouldResize,
              "DPF21a: 1:1 Startgeometrie bestaetigt embedded, kein Resize");

        g.parentW = 1668;
        g.parentH = 979;
        d = policy.evaluate(g, false);
        check(d.shouldResize && d.targetW == 1668 && d.targetH == 979,
              "DPF21a: Parent-Drag 1668x979 => Resize-Ziel 1668x979");

        d = policy.evaluate(g, false);
        check(!d.shouldResize, "DPF21a: identische Beobachtung => kein Doppel-Spam");

        g.childW = 1668;
        g.childH = 979;
        g.parentW = 1704;
        g.parentH = 1047;
        d = policy.evaluate(g, false);
        check(d.shouldResize && d.targetW == 1704 && d.targetH == 1047,
              "DPF21a: naechster Drag-Schritt 1704x1047 => Resize-Ziel");
    }

    /* DPF21b: startup restore protection. */
    {
        DpfX11ResizePolicy policy;

        X11WinGeom g{};
        g.valid = true;
        g.childW = 1140;
        g.childH = 800;
        g.parentW = 1140;
        g.parentH = 800;

        X11ResizeDecision d = policy.evaluate(g, false);
        check(policy.embeddedConfirmed() && !d.shouldResize, "DPF21b: Startbestaetigung 1140x800");

        g.parentW = 1668;
        g.parentH = 979;
        d = policy.evaluate(g, true);
        check(!d.shouldResize, "DPF21b: restorePending unterdrueckt jedes Resize");

        /* applySavedWindowSize() resized the child to 1400x900 while the
         * parent stayed at the unchanged 1140x800. */
        g.parentW = 1140;
        g.parentH = 800;
        g.childW = 1400;
        g.childH = 900;
        d = policy.evaluate(g, false);
        check(!d.shouldResize, "DPF21b: Child-Restore wird nicht bekämpft");
    }

    /* DPF21c: standalone WM titlebar frame (non-zero child offset). */
    {
        DpfX11ResizePolicy policy;

        X11WinGeom g{};
        g.valid = true;
        g.childX = 0;
        g.childY = 32;
        g.childW = 1140;
        g.childH = 800;
        g.parentW = 1140;
        g.parentH = 832;

        X11ResizeDecision d = policy.evaluate(g, false);
        check(!policy.embeddedConfirmed() && !d.shouldResize,
              "DPF21c: WM-Titelbalken-Frame nicht als embedded bestaetigt");

        g.parentW = 1800;
        g.parentH = 1200;
        d = policy.evaluate(g, false);
        check(!d.shouldResize, "DPF21c: Standalone-Frame loest kein Resize aus");
    }

    /* DPF21d: root parent (tiling WM / unreparented standalone). */
    {
        DpfX11ResizePolicy policy;

        X11WinGeom g{};
        g.valid = true;
        g.parentIsRoot = true;
        g.childW = 1140;
        g.childH = 800;
        g.parentW = 3840;
        g.parentH = 2160;

        X11ResizeDecision d = policy.evaluate(g, false);
        check(!policy.embeddedConfirmed() && !d.shouldResize,
              "DPF21d: Root-Parent nicht als embedded bestaetigt");

        d = policy.evaluate(g, false);
        check(!d.shouldResize, "DPF21d: Root-Parent liefert nie ein Resize");
    }

    /* DPF21e: min/max clamp to the UI geometry constraints. */
    {
        DpfX11ResizePolicy policy;

        X11WinGeom g{};
        g.valid = true;
        g.childW = 1140;
        g.childH = 800;
        g.parentW = 1140;
        g.parentH = 800;
        policy.evaluate(g, false);

        g.parentW = 500;
        g.parentH = 400;
        X11ResizeDecision d = policy.evaluate(g, false);
        check(d.shouldResize && d.targetW == 760 && d.targetH == 640,
              "DPF21e: 500x400 geklemmt auf Min 760x640");

        g.childW = 760;
        g.childH = 640;
        d = policy.evaluate(g, false);
        check(!d.shouldResize, "DPF21e: kein Resize wenn Child == Clamp-Ziel");

        g.parentW = 5000;
        g.parentH = 3000;
        d = policy.evaluate(g, false);
        check(d.shouldResize && d.targetW == 3840 && d.targetH == 2160,
              "DPF21e: 5000x3000 geklemmt auf Max 3840x2160");
    }
}

// ---------------------------------------------------------------------------
// DPF22 - WP-87a: Multi-Voice MIDI-Out & MPE-Out
// ---------------------------------------------------------------------------
void testDpf22MpeOut()
{
    std::printf("DPF22 - Multi-Voice MIDI-Out & MPE-Out (WP-87a)\n");

    PitchLabDpfPlugin plugin;

    /* Parameter contract: exact symbol, range, default and enum strings. */
    {
        Parameter pMode;
        plugin.testInitParameter(PL_PARAM_MIDI_OUT_MODE, pMode);
        const PL_ParamDesc* const dBend = pl_params_at(PL_PARAM_MPE_OUT_BEND_RANGE);
        check(dBend != nullptr, "DPF22a: mpeOutBendRange descriptor present");
        check(std::strcmp(static_cast<const char*>(pMode.symbol), "midiOutMode") == 0 &&
                  std::strcmp(static_cast<const char*>(pMode.name), "MIDI Out Mode") == 0 &&
                  near(pMode.ranges.min, 0.0f) && near(pMode.ranges.max, 2.0f) &&
                  near(pMode.ranges.def, 0.0f) && (pMode.hints & kParameterIsInteger) != 0 &&
                  pMode.enumValues.count == 3 &&
                  std::strcmp(static_cast<const char*>(pMode.enumValues.values[0].label),
                              "Pitch Detect") == 0 &&
                  std::strcmp(static_cast<const char*>(pMode.enumValues.values[1].label),
                              "Voices (MIDI)") == 0 &&
                  std::strcmp(static_cast<const char*>(pMode.enumValues.values[2].label),
                              "Voices (MPE)") == 0,
              "DPF22b: midiOutMode symbol/range/default/choices");

        Parameter pBend;
        plugin.testInitParameter(PL_PARAM_MPE_OUT_BEND_RANGE, pBend);
        check(std::strcmp(static_cast<const char*>(pBend.symbol), "mpeOutBendRange") == 0 &&
                  std::strcmp(static_cast<const char*>(pBend.name), "MPE Out Bend") == 0 &&
                  near(pBend.ranges.min, 1.0f) && near(pBend.ranges.max, 96.0f) &&
                  near(pBend.ranges.def, 48.0f) && (pBend.hints & kParameterIsInteger) != 0,
              "DPF22c: mpeOutBendRange symbol/range/default");
    }

    /* Channel Pressure builds a 2-byte 0xDn message; CC is 3-byte 0xBn. */
    {
        PL_MidiEvent ev{};
        ev.type = PL_MIDI_CHANNEL_PRESSURE;
        ev.channel = 3;
        ev.velocity = 77;
        MidiEvent me{};
        plugin.testBuildMidiOut(ev, me);
        check(me.size == 2 && me.data[0] == 0xD2 && me.data[1] == 77,
              "DPF22d: PL_MIDI_CHANNEL_PRESSURE -> 2-byte 0xD2 message");
        PL_MidiEvent cc{};
        cc.type = PL_MIDI_CC;
        cc.channel = 4;
        cc.note = 74;
        cc.velocity = 96;
        plugin.testBuildMidiOut(cc, me);
        check(me.size == 3 && me.data[0] == 0xB3 && me.data[1] == 74 && me.data[2] == 96,
              "DPF22e: PL_MIDI_CC -> 3-byte 0xB3 CC74 message");
    }

    /* Scale SATB + Voices (MPE): RPN/CC74, member pitch bends and member
     * Note-Ons on channels 2..5 arrive via the adapter MIDI-out sink. */
    plugin.testPrepare(48000.0, kBlock);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 4.0f); // Scale
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f); // WSOLA
    plugin.testSetParameter(PL_PARAM_HARMONY_KEY, 0.0f); // C
    plugin.testSetParameter(PL_PARAM_HARMONY_SCALE, 0.0f); // Major
    plugin.testSetParameter(PL_PARAM_HARMONY_VOICING, 10.0f); // SATB Choir
    plugin.testSetParameter(PL_PARAM_HARMONY_TRACK, 100.0f);
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 8.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);
    plugin.testSetParameter(PL_PARAM_MIDI_OUT_ENABLED, 1.0f);
    plugin.testSetParameter(PL_PARAM_MIDI_OUT_MODE, 2.0f); // Voices (MPE)
    plugin.testSetParameter(PL_PARAM_MPE_OUT_BEND_RANGE, 48.0f);
    for (int i = 0; i < 8; ++i)
        plugin.testService();

    std::vector<float> inL(kBlock), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock), outR(kBlock, 0.0f);
    const float* ip[2] = {inL.data(), inR.data()};
    float* op[2] = {outL.data(), outR.data()};

    const double twoPi = 6.28318530717958647692;
    const double inc = twoPi * 440.0 / 48000.0;
    double phase = 0.0;
    uint32_t nOut = 0;
    MidiEvent midiOut[256];

    bool sawRpn = false;
    bool sawCc74 = false;
    bool sawBendE1toE4 = false;
    bool sawNoteOn91to94 = false;
    bool sawPressureD1toD4 = false;
    bool noteOnOtherChannel = false;
    bool rpnIsThreeByte = true;
    bool bendIsThreeByte = true;
    bool pressureIsTwoByte = true;

    for (int b = 0; b < 420; ++b) {
        for (int i = 0; i < kBlock; ++i)
            inL[static_cast<size_t>(i)] =
                0.30f * static_cast<float>(std::sin(phase + inc * static_cast<double>(i)));
        phase = std::fmod(phase + inc * static_cast<double>(kBlock), twoPi);
        plugin.testRun(ip, op, kBlock, nullptr, 0, midiOut, 256, &nOut);
        for (uint32_t k = 0; k < nOut; ++k) {
            const MidiEvent& me = midiOut[k];
            if (me.size < 1) continue;
            const uint8_t st = me.data[0];
            const uint8_t hi = st & 0xF0;
            const int ch = (st & 0x0F) + 1;
            if (hi == 0xB0) {
                if (me.data[1] == 101 || me.data[1] == 100 || me.data[1] == 6 || me.data[1] == 38) {
                    if (ch == 1 || ch == 2) {
                        if (me.size != 3)
                            rpnIsThreeByte = false;
                        else
                            sawRpn = true;
                    }
                }
                if (ch >= 2 && ch <= 5 && me.data[1] == 74) {
                    if (me.size != 3)
                        rpnIsThreeByte = false;
                    else
                        sawCc74 = true;
                }
            }
            else if (hi == 0xE0) {
                if (me.size != 3) bendIsThreeByte = false;
                if (st >= 0xE1 && st <= 0xE4) sawBendE1toE4 = true;
            }
            else if (hi == 0xD0) {
                if (me.size != 2) pressureIsTwoByte = false;
                if (st >= 0xD1 && st <= 0xD4) sawPressureD1toD4 = true;
            }
            else if (hi == 0x90 && me.data[2] != 0) {
                if (st >= 0x91 && st <= 0x94)
                    sawNoteOn91to94 = true;
                else
                    noteOnOtherChannel = true;
            }
        }
    }

    check(sawRpn && rpnIsThreeByte, "DPF22f: RPN/MCM handshake as 3-byte 0xB0 messages");
    check(sawCc74, "DPF22g: CC74 timbre on member channels 2..5");
    check(sawBendE1toE4 && bendIsThreeByte, "DPF22h: 3-byte member pitch bends on 0xE1..0xE4");
    check(sawPressureD1toD4 && pressureIsTwoByte,
          "DPF22i: 2-byte Channel Pressure on 0xD1..0xD4 member channels");
    check(sawNoteOn91to94, "DPF22j: member Note-Ons on 0x91..0x94");
    check(!noteOnOtherChannel, "DPF22k: no Note-On outside member channels 2..5 (Ch 1 is master)");
}

// ---------------------------------------------------------------------------
// DPF23 - CLAP Note Expression translator (WP-87a)
// ---------------------------------------------------------------------------

struct ClapCapEv
{
    uint16_t type;
    int32_t expressionId;
    int32_t noteId;
    int16_t channel;
    int16_t key;
    double value;
};

struct ClapCapCtx
{
    ClapCapEv evs[512];
    int count = 0;
};

bool CLAP_ABI clapCapEmit(void* ctx, const clap_event_header_t* ev)
{
    ClapCapCtx* const c = static_cast<ClapCapCtx*>(ctx);
    if (c == nullptr || ev == nullptr || c->count >= 512) return false;
    ClapCapEv& out = c->evs[c->count++];
    std::memset(&out, 0, sizeof(out));
    out.type = ev->type;
    if (ev->type == CLAP_EVENT_NOTE_ON || ev->type == CLAP_EVENT_NOTE_OFF) {
        const clap_event_note_t* const n = reinterpret_cast<const clap_event_note_t*>(ev);
        out.noteId = n->note_id;
        out.channel = n->channel;
        out.key = n->key;
        out.value = n->velocity;
    }
    else if (ev->type == CLAP_EVENT_NOTE_EXPRESSION) {
        const clap_event_note_expression_t* const x =
            reinterpret_cast<const clap_event_note_expression_t*>(ev);
        out.expressionId = x->expression_id;
        out.noteId = x->note_id;
        out.channel = x->channel;
        out.key = x->key;
        out.value = x->value;
    }
    else {
        out.expressionId = -999;
    }
    return true;
}

void clapFeed(pldpf::ClapNoteExprTranslator& tr, uint32_t frame, uint8_t b0, uint8_t b1, uint8_t b2,
              int mode, int monoRange, int mpeRange, ClapCapCtx& cap)
{
    const uint8_t data[3] = {b0, b1, b2};
    tr.processMidiOut(frame, data, 3u, mode, monoRange, mpeRange, &clapCapEmit, &cap);
}

bool clapNear(double a, double b, double tol)
{
    return std::fabs(a - b) <= tol;
}

void testDpf23ClapNoteExpr()
{
    std::printf("DPF23 - CLAP Note Expression Translator (WP-87a)\n");
    {
        pldpf::ClapNoteExprTranslator tr;
        ClapCapCtx cap;
        const uint32_t bend14 = 10240u; /* +12 st at bend range 48 */
        int ch, i;
        bool orderOk = true;
        bool distinctOk = true;
        bool noRawMidi = true;
        int32_t seenIds[16];
        std::memset(seenIds, 0, sizeof(seenIds));

        for (ch = 0; ch < 16; ++ch) {
            /* RPN / MCM noise must never leak into native CLAP output. */
            clapFeed(tr, 0, 0xB0, 101, 0, 2, 24, 48, cap);
            clapFeed(tr, 0, 0xB0, 100, 6, 2, 24, 48, cap);
            clapFeed(tr, 0, 0xB0, 6, 15, 2, 24, 48, cap);
            clapFeed(tr, 0, 0xB0, 38, 0, 2, 24, 48, cap);
            clapFeed(tr, 0, static_cast<uint8_t>(0xE0 | ch), static_cast<uint8_t>(bend14 & 0x7Fu),
                     static_cast<uint8_t>((bend14 >> 7) & 0x7Fu), 2, 24, 48, cap);
            clapFeed(tr, 0, static_cast<uint8_t>(0xB0 | ch), 74, 127, 2, 24, 48, cap);
            clapFeed(tr, 0, static_cast<uint8_t>(0x90 | ch), static_cast<uint8_t>(48 + ch), 100, 2,
                     24, 48, cap);
            clapFeed(tr, 0, static_cast<uint8_t>(0xD0 | ch), 100, 0, 2, 24, 48, cap);
        }
        for (i = 0; i < cap.count; ++i) {
            if (cap.evs[i].type != CLAP_EVENT_NOTE_ON &&
                cap.evs[i].type != CLAP_EVENT_NOTE_EXPRESSION)
                noRawMidi = false;
        }
        for (ch = 0; ch < 16; ++ch) {
            const int base = ch * 4;
            if (base + 3 >= cap.count) {
                orderOk = false;
                break;
            }
            const ClapCapEv& on = cap.evs[base];
            const ClapCapEv& tune = cap.evs[base + 1];
            const ClapCapEv& bright = cap.evs[base + 2];
            const ClapCapEv& press = cap.evs[base + 3];
            const int32_t nid = on.noteId;
            if (on.type != CLAP_EVENT_NOTE_ON || on.channel != ch || on.key != 48 + ch ||
                !clapNear(on.value, 100.0 / 127.0, 1e-6))
                orderOk = false;
            if (tune.type != CLAP_EVENT_NOTE_EXPRESSION ||
                tune.expressionId != CLAP_NOTE_EXPRESSION_TUNING || tune.noteId != nid ||
                tune.channel != ch || tune.key != 48 + ch || !clapNear(tune.value, 12.0, 0.02))
                orderOk = false;
            if (bright.type != CLAP_EVENT_NOTE_EXPRESSION ||
                bright.expressionId != CLAP_NOTE_EXPRESSION_BRIGHTNESS || bright.noteId != nid ||
                bright.channel != ch || !clapNear(bright.value, 1.0, 1e-6))
                orderOk = false;
            if (press.type != CLAP_EVENT_NOTE_EXPRESSION ||
                press.expressionId != CLAP_NOTE_EXPRESSION_PRESSURE || press.noteId != nid ||
                press.channel != ch || !clapNear(press.value, 100.0 / 127.0, 1e-6))
                orderOk = false;
            for (int k = 0; k < ch; ++k)
                if (seenIds[k] == nid) distinctOk = false;
            seenIds[ch] = nid;
        }
        check(
            cap.count == 64 && orderOk && distinctOk && noRawMidi && tr.activeNoteCount() == 16,
            "DPF23a 16-voice MPE -> NOTE_ON -> TUNING -> BRIGHTNESS -> PRESSURE, no RPN/raw MIDI");
    }
    {
        pldpf::ClapNoteExprTranslator tr;
        ClapCapCtx cap;
        int i;
        int32_t nid;
        int32_t tuneNoteId = -1;
        double tuneVal = -999.0;
        double pressFirst = -1.0;
        double pressLast = -1.0;
        int pressCount = 0;
        clapFeed(tr, 0, 0x90, 60, 100, 2, 24, 48, cap);
        nid = (cap.count > 0) ? cap.evs[0].noteId : -1;
        clapFeed(tr, 0, 0xB0, 74, 64, 2, 24, 48, cap);
        clapFeed(tr, 0, 0xD0, 127, 0, 2, 24, 48, cap);
        clapFeed(tr, 8, 0xE0, static_cast<uint8_t>(10240u & 0x7Fu),
                 static_cast<uint8_t>((10240u >> 7) & 0x7Fu), 2, 24, 48, cap);
        clapFeed(tr, 16, 0xD0, 0, 0, 2, 24, 48, cap);
        for (i = 0; i < cap.count; ++i) {
            if (cap.evs[i].type == CLAP_EVENT_NOTE_EXPRESSION &&
                cap.evs[i].expressionId == CLAP_NOTE_EXPRESSION_TUNING)
            {
                tuneVal = cap.evs[i].value;
                tuneNoteId = cap.evs[i].noteId;
            }
            if (cap.evs[i].type == CLAP_EVENT_NOTE_EXPRESSION &&
                cap.evs[i].expressionId == CLAP_NOTE_EXPRESSION_PRESSURE)
            {
                if (pressCount == 0) pressFirst = cap.evs[i].value;
                pressLast = cap.evs[i].value;
                ++pressCount;
            }
        }
        check(nid >= 0 && tuneNoteId == nid && clapNear(tuneVal, 12.0, 0.02) && pressCount >= 2 &&
                  clapNear(pressFirst, 1.0, 1e-6) && clapNear(pressLast, 0.0, 1e-6),
              "DPF23b sustained TUNING +12.0 st and PRESSURE 1.0 -> 0.0 target note_id");
    }
    {
        pldpf::ClapNoteExprTranslator tr;
        ClapCapCtx cap;
        int32_t id0, id1;
        int i;
        bool offOk = true;

        clapFeed(tr, 0, 0x90, 60, 100, 2, 24, 48, cap);
        clapFeed(tr, 0, 0x91, 64, 90, 2, 24, 48, cap);
        id0 = cap.evs[0].noteId;
        id1 = cap.evs[1].noteId;
        check(tr.activeNoteCount() == 2, "DPF23c0 two active MPE notes");

        cap.count = 0;
        clapFeed(tr, 0, 0x80, 60, 0, 2, 24, 48, cap);
        check(cap.count == 1 && cap.evs[0].type == CLAP_EVENT_NOTE_OFF &&
                  cap.evs[0].noteId == id0 && cap.evs[0].key == 60 && tr.activeNoteCount() == 1,
              "DPF23c1 Note-Off closes matching note_id");

        cap.count = 0;
        clapFeed(tr, 0, 0xB1, 123, 0, 2, 24, 48, cap);
        check(cap.count == 1 && cap.evs[0].type == CLAP_EVENT_NOTE_OFF &&
                  cap.evs[0].noteId == id1 && cap.evs[0].key == 64 && tr.activeNoteCount() == 0,
              "DPF23c2 CC123 closes remaining channel note");

        tr.reset();
        cap.count = 0;
        clapFeed(tr, 0, 0x90, 60, 100, 1, 24, 48, cap);
        clapFeed(tr, 0, 0x90, 64, 100, 1, 24, 48, cap);
        id0 = cap.evs[0].noteId;
        id1 = cap.evs[1].noteId;
        cap.count = 0;
        clapFeed(tr, 0, 0xB0, 120, 0, 1, 24, 48, cap);
        for (i = 0; i < cap.count; ++i) {
            if (cap.evs[i].type != CLAP_EVENT_NOTE_OFF ||
                (cap.evs[i].noteId != id0 && cap.evs[i].noteId != id1))
                offOk = false;
        }
        check(cap.count == 2 && offOk && tr.activeNoteCount() == 0,
              "DPF23c3 CC120 All-Sound-Off closes poly key notes");
    }
    {
        pldpf::ClapNoteExprTranslator tr;
        ClapCapCtx cap;
        int32_t ids[16];
        int key, i;
        bool onOk = true, offOk = true, distinctOk = true;
        std::memset(ids, 0, sizeof(ids));

        for (key = 0; key < 16; ++key)
            clapFeed(tr, 0, 0x90, static_cast<uint8_t>(40 + key), 100, 1, 24, 48, cap);
        for (key = 0; key < 16; ++key) {
            if (key >= cap.count || cap.evs[key].type != CLAP_EVENT_NOTE_ON ||
                cap.evs[key].channel != 0 || cap.evs[key].key != 40 + key)
                onOk = false;
            else
                ids[key] = cap.evs[key].noteId;
            for (i = 0; i < key; ++i)
                if (ids[i] == ids[key]) distinctOk = false;
        }
        check(cap.count == 16 && onOk && distinctOk && tr.activeNoteCount() == 16,
              "DPF23d1 Voices (MIDI) 16 notes get 16 distinct note_ids on Ch 0");

        cap.count = 0;
        clapFeed(tr, 0, 0x90, 40, 90, 1, 24, 48, cap);
        check(cap.count == 2 && cap.evs[0].type == CLAP_EVENT_NOTE_OFF &&
                  cap.evs[0].noteId == ids[0] && cap.evs[1].type == CLAP_EVENT_NOTE_ON &&
                  cap.evs[1].noteId != ids[0] && cap.evs[1].key == 40 && tr.activeNoteCount() == 16,
              "DPF23d2 same-key retrigger pairs Note-Off -> Note-On");
        if (cap.count == 2) ids[0] = cap.evs[1].noteId;

        cap.count = 0;
        for (key = 0; key < 16; ++key)
            clapFeed(tr, 0, 0x80, static_cast<uint8_t>(40 + key), 0, 1, 24, 48, cap);
        for (key = 0; key < 16; ++key) {
            if (key >= cap.count || cap.evs[key].type != CLAP_EVENT_NOTE_OFF ||
                cap.evs[key].noteId != ids[key] || cap.evs[key].key != 40 + key)
                offOk = false;
        }
        check(cap.count == 16 && offOk && tr.activeNoteCount() == 0,
              "DPF23d3 16 matching Note-Offs close by key 1:1");
    }
}

} // namespace

int main()
{
    std::printf("PitchLab DPF-Adapter-Tests (DPF1..DPF23)\n\n");

    setDefaultsForConstruction();

    testDpf1Parameters();
    testDpf2AudioMidi();
    testDpf3Latency();
    testDpf4StateLifecycle();
    testDpf5PreviewTelemetry();
    testDpf6AnalyzerStability();
    testDpf7HarmonyScale();
    testDpf8HarmonyLegato();
    testDpf9MidiChord();
    testDpf10ChoirPull();
    testDpf10bZeroSpike();
    testDpf11ChordHoldAndNn64();
    testDpf12MetadataAndUiState();
    testDpf13VoiceHumanizing();
    testDpf14VoiceUnison();
    testDpf15PackageA();
    testDpf16ThreadStress();
    testDpf17MidiOverflow();
    testDpf18SingleStartupRebuild();
    testDpf19SidechainAudioPorts();
    testDpf20OfflineBounce();
    testDpf21X11ResizePolicy();
    testDpf22MpeOut();
    testDpf23ClapNoteExpr();

    std::printf("\n%s (%d Fehler)\n", (g_failures == 0) ? "ALLE TESTS BESTANDEN" : "FEHLER",
                g_failures);
    return (g_failures == 0) ? 0 : 1;
}
