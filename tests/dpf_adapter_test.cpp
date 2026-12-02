/*
 * PitchLab - DPF adapter tests (Package I): DPF1..DPF6.
 *
 * Built only when PL_WITH_DPF=ON and PL_BUILD_TESTS=ON. The plugin class is
 * compiled with PL_DPF_TEST_HOOKS, which exposes deterministic prepare/run/
 * service hooks and disables the background service thread.
 */
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <vector>

#include "PitchLabDpfPlugin.hpp"
#include "pl_fft.h"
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

} // namespace

int main()
{
    std::printf("PitchLab DPF-Adapter-Tests (DPF1..DPF6)\n\n");

    setDefaultsForConstruction();

    testDpf1Parameters();
    testDpf2AudioMidi();
    testDpf3Latency();
    testDpf4StateLifecycle();
    testDpf5PreviewTelemetry();
    testDpf6AnalyzerStability();

    std::printf("\n%s (%d Fehler)\n", (g_failures == 0) ? "ALLE TESTS BESTANDEN" : "FEHLER",
                g_failures);
    return (g_failures == 0) ? 0 : 1;
}
