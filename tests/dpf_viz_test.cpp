/*
 * PitchLab - headless DPF visualization tests (WP-89): V1..V3.
 *
 * The test drives DpfVizStage with a real Dear ImGui context but WITHOUT any
 * window, OpenGL context, X11 connection or Xvfb display:
 *   ImGui::CreateContext() -> NewFrame() -> stage.draw() -> End() -> Render().
 * All hit-testing, smoothing and curve logic runs exactly as in the plugin.
 *
 * V1  Multi-Res split line: drag starts one host edit, moves at most once per
 *     frame, ends on release, never follows the cursor afterwards, and is
 *     cancelled cleanly when the motor or tab changes mid-drag.
 * V2  Src-k64 / NN-k64 envelopes are visible while a voice is active and fade
 *     to the floor when activeVoices drops to 0 (even while still singing).
 * V3  Phase Vocoder (motor 0) shows the UI-thread cepstrum envelope, hides the
 *     NN curve, tracks the formant peak and fades in silence / Ignore mode.
 * V4  Pitch Min/Max overlay geometry.
 * V5  WP-101: live Formant Depth/Shift Target curve and the multi-voice
 *     Formant Corridor (LPC and Phase Vocoder).
 * V6  WP-109: Piano-Roll vertical zoom, Auto-Fit math, asymmetric damping
 *     and the headless header controls (V6a..V6c).
 *
 * Built only when PL_WITH_DPF=ON and PL_BUILD_TESTS=ON.
 */
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "imgui.h"

#include "DpfTelemetryBridge.hpp"
#include "DpfUiStyle.hpp"
#include "DpfVizStage.hpp"
#include "pl_instance.h"
#include "pl_params.h"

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

constexpr float kPi = 3.14159265358979323846f;
constexpr float kFMin = 40.0f;
constexpr float kFMax = 16000.0f;
constexpr int   kBlock = 256;
constexpr float kDt = 1.0f / 60.0f;

/* Plot geometry of drawSpectrum() for the 1280x720 stage used here:
 * content = (10,48), csize = (1260,662)
 * r = { 10+42, 48+14, 1260-42-18, 662-14-40 } = { 52, 62, 1200, 608 }. */
constexpr float kPlotX = 52.0f;
constexpr float kPlotW = 1200.0f;
constexpr float kPlotY = 62.0f;
constexpr float kPlotH = 608.0f;

float freqToX(float hz)
{
    hz = std::max(kFMin, std::min(kFMax, hz));
    return kPlotX
         + std::log(hz / kFMin) / std::log(kFMax / kFMin) * kPlotW;
}

float xToFreq(float x)
{
    const float t = std::max(0.0f, std::min(1.0f, (x - kPlotX) / kPlotW));
    return kFMin * std::pow(kFMax / kFMin, t);
}

/* ------------------------------------------------------------------ */
/*                             Mock host                              */
/* ------------------------------------------------------------------ */
struct MockHost : pldpf::DpfVizHost
{
    DpfTelemetryBridge bridge;
    /* WP-120: synthetic clock for deterministic offline-bounce tests. */
    int64_t nowNs = 0;
    float params[PL_PARAM_COUNT] = {};
    int   beginEdits[PL_PARAM_COUNT] = {};
    int   endEdits[PL_PARAM_COUNT] = {};
    int   setCount = 0;   /* vizSetParam calls in the current frame */
    double sr = 48000.0;

    MockHost()
    {
        for (int i = 0; i < PL_PARAM_COUNT; ++i)
        {
            const PL_ParamDesc* const d = pl_params_at(i);
            params[i] = (d != nullptr) ? static_cast<float>(d->def) : 0.0f;
        }
        bridge.setUiVisible(true);
        bridge.bind(nullptr);
    }

    const DpfTelemetryBridge* vizTelemetry() const override { return &bridge; }
    int64_t vizNowNs() const override { return nowNs; }
    double vizSampleRate() const override { return sr; }
    float vizParam(int index) const override
    {
        return (index >= 0 && index < PL_PARAM_COUNT) ? params[index] : 0.0f;
    }
    void vizSetParam(int index, float value) override
    {
        if (index >= 0 && index < PL_PARAM_COUNT)
            params[index] = value;
        ++setCount;
    }
    void vizBeginEdit(int index) override
    {
        if (index >= 0 && index < PL_PARAM_COUNT)
            ++beginEdits[index];
    }
    void vizEndEdit(int index) override
    {
        if (index >= 0 && index < PL_PARAM_COUNT)
            ++endEdits[index];
    }
    void vizPreviewNote(int, bool) override {}
};

/* ------------------------------------------------------------------ */
/*                         Headless ImGui rig                         */
/* ------------------------------------------------------------------ */
void renderFrameSized(pldpf::DpfVizStage& stage, pldpf::DpfVizHost& host,
                      ImVec2 mouse, bool mouseDown, float dt,
                      float stageW, float stageH,
                      float wheel = 0.0f, bool ctrl = false)
{
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = dt;
    io.MousePos = mouse;
    io.MouseDown[0] = mouseDown;
    io.MouseWheel = wheel;
    io.AddKeyEvent(ImGuiMod_Ctrl, ctrl);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(1280.0f, 720.0f));
    ImGui::Begin("##viztest", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
                 | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
                 | ImGuiWindowFlags_NoScrollWithMouse
                 | ImGuiWindowFlags_NoSavedSettings);
    stage.draw(host, ImVec2(0.0f, 0.0f), ImVec2(stageW, stageH), dt);
    ImGui::End();
    ImGui::Render();
}

void renderFrame(pldpf::DpfVizStage& stage, pldpf::DpfVizHost& host,
                 ImVec2 mouse, bool mouseDown, float dt)
{
    renderFrameSized(stage, host, mouse, mouseDown, dt, 1280.0f, 720.0f);
}

/* WP-109: center of the "Fit" pill in the Pitch & Piano stage header, using
 * the same layout math as DpfVizStage::drawStageHeader(). */
ImVec2 pitchZoomFitPillCenter(float stageW)
{
    const bool narrow = stageW < 900.0f;
    const char* const tabs[4] = {
        narrow ? "Pitch" : "Pitch & Piano",
        narrow ? "Spectrum" : "Spectrum & Formant",
        "Waterfall",
        narrow ? "X-Ray" : "Engine X-Ray"
    };
    float tabsEndX = 12.0f;
    for (int i = 0; i < 4; ++i)
        tabsEndX += pldpf::textWidth(tabs[i], 11.5f, pldpf::uiFont()) + 18.0f
                  + 2.0f;

    const char* const labels[4] = { "In 1", "In 2", "MIDI", "Voices" };
    float pillsW = 0.0f;
    for (int i = 0; i < 4; ++i)
        pillsW += pldpf::textWidth(labels[i], 9.5f) + 14.0f + 4.0f;

    const float right = stageW - 12.0f;
    const float minusW = 22.0f;
    const float readoutW = 50.0f;
    const float plusW = 22.0f;
    const float fitW = pldpf::textWidth("Fit", 9.5f) + 14.0f;
    const float capsuleW = minusW + readoutW + plusW + fitW;
    const float zoomLabelW = pldpf::textWidth("Zoom:", 10.0f, pldpf::monoFont())
                           + 6.0f;
    const float sepGap = 18.0f;
    const float groupW = zoomLabelW + capsuleW + sepGap + pillsW;
    const float gx = std::max(tabsEndX + 8.0f, right - groupW);
    const float cx = gx + zoomLabelW;
    return ImVec2(cx + minusW + readoutW + plusW + 0.5f * fitW,
                  7.0f + 13.0f);
}

/* ------------------------------------------------------------------ */
/*        Real core instance bound to the telemetry bridge            */
/* ------------------------------------------------------------------ */
struct InstanceRig
{
    PL_Instance* inst = nullptr;
    PL_ParamBlock block = {};
    MockHost host;

    InstanceRig()
    {
        for (int i = 0; i < PL_PARAM_COUNT; ++i)
        {
            const PL_ParamDesc* const d = pl_params_at(i);
            block.value[i] = (d != nullptr) ? static_cast<float>(d->def) : 0.0f;
        }
        block.generation = 1u;

        inst = pl_instance_create();
        if (inst != nullptr)
        {
            const int rc = pl_instance_prepare(inst, 48000.0, kBlock, 2, 2,
                                               &block);
            if (rc != 0)
            {
                std::printf("  FAIL: pl_instance_prepare rc=%d\n", rc);
                ++g_failures;
            }
            host.bridge.bind(inst);
            host.bridge.setUiVisible(true);
        }
    }

    ~InstanceRig()
    {
        if (inst != nullptr)
            pl_instance_destroy(&inst);
    }

    void setParam(int id, float value)
    {
        block.value[id] = value;
        host.params[id] = value;
        if (inst != nullptr)
            pl_instance_set_param(inst, static_cast<PL_ParamId>(id), value);
    }

    void service() { if (inst != nullptr) pl_instance_service(inst); }

    void serviceN(int n) { for (int i = 0; i < n; ++i) service(); }

    /* Run the control thread until every requested reconfigure is active
     * (last-wish-wins requests are applied one category per service call). */
    void forceReady()
    {
        if (inst == nullptr)
            return;
        for (int i = 0; i < 400 && pl_instance_reconfigure_pending(inst); ++i)
            service();
        serviceN(8);
    }

    void processBlock(const float* in, int n,
                      const PL_MidiInEvent* events, int nEvents)
    {
        if (inst == nullptr)
            return;
        float outL[kBlock] = {};
        float outR[kBlock] = {};
        const float* ip[2] = { in, in };
        float* op[2] = { outL, outR };
        PL_MidiOutEvent outEvents[PL_INSTANCE_MAX_OUT_EVENTS];
        int nOut = 0;
        pl_instance_begin_block(inst, &block);
        pl_instance_process(inst, ip, op, 2, 2, n, events, nEvents,
                            outEvents, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        /* UI thread sees exactly the samples the audio path produced. */
        host.bridge.pushAnalysis(in, outL, static_cast<uint32_t>(n));
    }

    PL_UiState ui()
    {
        PL_UiState u {};
        if (inst != nullptr)
            pl_instance_get_ui(inst, &u);
        return u;
    }
};

/* Additive vowel-like signal: harmonic series with a formant resonance and an
 * optional high-frequency roll-off. Phase-continuous across blocks. */
struct VowelSynth
{
    double phase = 0.0;
    /* WP-101 (V5): true = flat harmonic amplitudes (no 1/h tilt), so the LPC
     * envelope's global maximum is the formant hump itself. Default false
     * keeps V1..V4 bit-identical. */
    bool flatTilt = false;

    double harmAmp(int h, double f, float formantHz, float formantBw,
                   float hiCutHz) const
    {
        double a = (flatTilt ? 1.0 : (1.0 / static_cast<double>(h)))
                 / (1.0 + std::pow((f - formantHz) / formantBw, 2.0));
        if (hiCutHz > 0.0f)
            a *= std::exp(-std::pow(f / hiCutHz, 2.0));
        return a;
    }

    void fill(float* dst, int n, float f0, float formantHz, float formantBw,
              float hiCutHz, float amp)
    {
        const int maxH = std::max(1, static_cast<int>(6000.0f / f0));
        double sumA = 0.0;
        for (int h = 1; h <= maxH; ++h)
            sumA += harmAmp(h, static_cast<double>(h) * f0, formantHz,
                            formantBw, hiCutHz);
        const double gain = (sumA > 1.0e-9) ? (amp / (0.5 * sumA)) : 0.0;
        for (int i = 0; i < n; ++i)
        {
            const double t = phase + static_cast<double>(i) * f0 / 48000.0;
            double s = 0.0;
            for (int h = 1; h <= maxH; ++h)
            {
                const double f = static_cast<double>(h) * f0;
                s += harmAmp(h, f, formantHz, formantBw, hiCutHz)
                   * std::sin(2.0 * M_PI * t * h);
            }
            dst[i] = static_cast<float>(s * gain);
        }
        phase += static_cast<double>(n) * f0 / 48000.0;
        phase -= std::floor(phase);
    }
};

void pushBlocks(InstanceRig& rig, VowelSynth& synth, int blocks,
                float f0, float formantHz, float formantBw, float hiCutHz,
                float amp, const PL_MidiInEvent* firstEvents, int nFirstEvents)
{
    float in[kBlock];
    for (int b = 0; b < blocks; ++b)
    {
        synth.fill(in, kBlock, f0, formantHz, formantBw, hiCutHz, amp);
        rig.service();
        const bool first = (b == 0);
        rig.processBlock(in, kBlock, first ? firstEvents : nullptr,
                         first ? nFirstEvents : 0);
    }
}

int binForHz(float hz) { return static_cast<int>(std::lround(hz * 2048.0f / 48000.0f)); }

float bandMax(const float* db, int b0, int b1)
{
    float m = -1.0e9f;
    for (int b = std::max(0, b0); b <= b1 && b < 1025; ++b)
        m = std::max(m, db[b]);
    return m;
}

/* WP-101: standard deviation of a curve inside a frequency band (dB). */
float bandStd(const float* db, float loHz, float hiHz)
{
    const int b0 = binForHz(loHz);
    const int b1 = binForHz(hiHz);
    double mean = 0.0;
    int n = 0;
    for (int b = std::max(0, b0); b <= b1 && b < 1025; ++b)
    {
        mean += static_cast<double>(db[b]);
        ++n;
    }
    if (n <= 1)
        return 0.0f;
    mean /= static_cast<double>(n);
    double var = 0.0;
    for (int b = std::max(0, b0); b <= b1 && b < 1025; ++b)
    {
        const double d = static_cast<double>(db[b]) - mean;
        var += d * d;
    }
    return static_cast<float>(std::sqrt(var / static_cast<double>(n)));
}

/* WP-101: frequency of the highest bin inside a band. */
float peakHzInBand(const float* db, float loHz, float hiHz)
{
    const int b0 = binForHz(loHz);
    const int b1 = binForHz(hiHz);
    float best = -1.0e9f;
    int bestB = b0;
    for (int b = std::max(0, b0); b <= b1 && b < 1025; ++b)
    {
        if (db[b] > best)
        {
            best = db[b];
            bestB = b;
        }
    }
    return static_cast<float>(bestB) * 48000.0f / 2048.0f;
}

/* Mean absolute curve difference, 150..4500 Hz (Target vs Src check). */
float meanAbsDiff(const float* a, const float* b, float loHz, float hiHz)
{
    const int b0 = binForHz(loHz);
    const int b1 = binForHz(hiHz);
    double sum = 0.0;
    int n = 0;
    for (int i = std::max(0, b0); i <= b1 && i < 1025; ++i)
    {
        sum += std::fabs(static_cast<double>(a[i]) - static_cast<double>(b[i]));
        ++n;
    }
    return (n > 0) ? static_cast<float>(sum / static_cast<double>(n)) : 0.0f;
}

/* Mean curve level in a frequency band (dB). */
float bandMean(const float* db, float loHz, float hiHz)
{
    const int b0 = binForHz(loHz);
    const int b1 = binForHz(hiHz);
    double sum = 0.0;
    int n = 0;
    for (int b = std::max(0, b0); b <= b1 && b < 1025; ++b)
    {
        sum += static_cast<double>(db[b]);
        ++n;
    }
    return (n > 0) ? static_cast<float>(sum / static_cast<double>(n)) : 0.0f;
}

/* Push audio and render the stage until the 100 ms smoothers have settled. */
void settleFrames(pldpf::DpfVizStage& stage, InstanceRig& rig,
                  VowelSynth& synth, int frames, float f0, float formantHz,
                  float formantBw, float hiCutHz, float amp)
{
    for (int f = 0; f < frames; ++f)
    {
        pushBlocks(rig, synth, 4, f0, formantHz, formantBw, hiCutHz, amp,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }
}

/* ------------------------------------------------------------------ */
/* V1 - Multi-Res split line drag & release                          */
/* ------------------------------------------------------------------ */
void testV1SplitDrag()
{
    std::printf("V1 - Multi-Res Split-Linie: Drag/Release\n");

    MockHost host;
    host.params[PL_PARAM_ENGINE_MOTOR] = 4.0f;           /* Multi-Res */
    host.params[PL_PARAM_MULTIRES_SPLIT_HZ] = 1200.0f;

    pldpf::DpfVizStage stage;
    stage.setTab(pldpf::DpfVizStage::TabSpectrum);

    const int splitId = static_cast<int>(PL_PARAM_MULTIRES_SPLIT_HZ);
    const float yMid = kPlotY + 0.5f * kPlotH;
    const float x1200 = freqToX(1200.0f);
    const float x2400 = freqToX(2400.0f);

    check(std::fabs(xToFreq(x1200) - 1200.0f) < 25.0f,
          "V1 Plot-Geometrie (1200 Hz) konsistent");

    /* Establish layout. */
    renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
    check(host.beginEdits[splitId] == 0 && host.endEdits[splitId] == 0,
          "V1 neutraler Frame ohne Edit-Geste");

    /* Press on the line. */
    host.setCount = 0;
    renderFrame(stage, host, ImVec2(x1200, yMid), true, kDt);
    check(stage.testIsSplitDragging(), "V1 Druck startet Drag");
    check(host.beginEdits[splitId] == 1, "V1 vizBeginEdit genau einmal");
    check(host.endEdits[splitId] == 0, "V1 kein vizEndEdit waehrend Druck");
    check(host.setCount <= 1, "V1 hoechstens ein vizSetParam im Druckframe");

    /* Drag toward 2400 Hz over five frames. */
    bool atMostOneSet = true;
    for (int i = 1; i <= 5; ++i)
    {
        const float x = x1200 + (x2400 - x1200) * (static_cast<float>(i) / 5.0f);
        host.setCount = 0;
        renderFrame(stage, host, ImVec2(x, yMid), true, kDt);
        if (host.setCount > 1)
            atMostOneSet = false;
    }
    check(atMostOneSet, "V1 hoechstens ein vizSetParam pro Drag-Frame");
    check(host.params[splitId] >= 1800.0f && host.params[splitId] <= 3200.0f,
          "V1 Split wandert in Richtung 2400 Hz");
    check(host.beginEdits[splitId] == 1, "V1 keine zweite Edit-Geste im Drag");

    /* Release. */
    renderFrame(stage, host, ImVec2(x2400, yMid), false, kDt);
    check(!stage.testIsSplitDragging(), "V1 Release beendet den Drag");
    check(host.endEdits[splitId] == 1, "V1 vizEndEdit genau einmal nach Release");

    /* The old bug: the line stuck to the cursor. */
    const float splitAfterRelease = host.params[splitId];
    for (int i = 0; i < 5; ++i)
        renderFrame(stage, host, ImVec2(freqToX(500.0f), yMid), false, kDt);
    check(host.params[splitId] == splitAfterRelease,
          "V1 Linie folgt der Maus nach Release NICHT mehr");

    /* Second drag, then switch motor 4 -> 0 mid-drag. */
    const float xNow = freqToX(host.params[splitId]);
    renderFrame(stage, host, ImVec2(xNow, yMid), true, kDt);
    check(stage.testIsSplitDragging(), "V1 zweiter Drag startet");
    check(host.beginEdits[splitId] == 2, "V1 zweites vizBeginEdit");
    host.params[PL_PARAM_ENGINE_MOTOR] = 0.0f;
    renderFrame(stage, host, ImVec2(xNow, yMid), true, kDt);
    check(!stage.testIsSplitDragging(), "V1 Motorwechsel beendet den Drag");
    check(host.endEdits[splitId] == 2, "V1 vizEndEdit nach Motorwechsel");
    renderFrame(stage, host, ImVec2(xNow, yMid), false, kDt);

    /* Third drag, then switch tab mid-drag. */
    host.params[PL_PARAM_ENGINE_MOTOR] = 4.0f;
    const float xNow2 = freqToX(host.params[splitId]);
    renderFrame(stage, host, ImVec2(xNow2, yMid), false, kDt);
    renderFrame(stage, host, ImVec2(xNow2, yMid), true, kDt);
    check(stage.testIsSplitDragging(), "V1 dritter Drag startet");
    check(host.beginEdits[splitId] == 3, "V1 drittes vizBeginEdit");
    stage.setTab(pldpf::DpfVizStage::TabPitch);
    renderFrame(stage, host, ImVec2(xNow2, yMid), true, kDt);
    check(!stage.testIsSplitDragging(), "V1 Tabwechsel beendet den Drag");
    check(host.endEdits[splitId] == 3, "V1 vizEndEdit nach Tabwechsel");
    renderFrame(stage, host, ImVec2(xNow2, yMid), false, kDt);

    check(host.beginEdits[splitId] == host.endEdits[splitId],
          "V1 vizBeginEdit/vizEndEdit strikt 1:1");
}

/* ------------------------------------------------------------------ */
/* V2 - Src/NN envelopes follow activeVoices                         */
/* ------------------------------------------------------------------ */
void testV2ActiveVoiceFade()
{
    std::printf("V2 - Src-k64/NN-k64 Fade bei activeVoices == 0\n");

    InstanceRig rig;
    rig.setParam(PL_PARAM_PITCH_SOURCE, 3.0f);   /* MIDI Poly */
    rig.setParam(PL_PARAM_ENGINE_MOTOR, 3.0f);   /* WSOLA */
    rig.setParam(PL_PARAM_FORMANT_MODE, 1.0f);   /* Preserve */
    rig.setParam(PL_PARAM_FORMANT_MODEL, 1.0f);  /* Default NN */
    rig.setParam(PL_PARAM_DRY_WET, 100.0f);
    rig.forceReady();

    VowelSynth synth;
    PL_MidiInEvent noteOn {};
    noteOn.sampleOffset = 0;
    noteOn.type = PL_MIDIIN_NOTE_ON;
    noteOn.channel = 1;
    noteOn.note = 64;
    noteOn.velocity = 100;

    /* Let the freshly swapped engine settle before pressing a key. */
    pushBlocks(rig, synth, 20, 220.0f, 750.0f, 150.0f, 0.0f, 0.18f,
               nullptr, 0);
    pushBlocks(rig, synth, 90, 220.0f, 750.0f, 150.0f, 0.0f, 0.18f,
               &noteOn, 1);

    PL_UiState ui = rig.ui();
    check(ui.activeVoices >= 1, "V2 Stimme aktiv nach Note-On");
    check(ui.voiced != 0 && ui.f0 > 150.0f && ui.f0 < 320.0f,
          "V2 Detection: voiced ~220 Hz");

    pldpf::DpfVizStage stage;
    stage.setTab(pldpf::DpfVizStage::TabSpectrum);

    for (int f = 0; f < 12; ++f)
    {
        pushBlocks(rig, synth, 4, 220.0f, 750.0f, 150.0f, 0.0f, 0.18f,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }
    check(stage.testSrcEnvelopeVisible(), "V2 Src-k64 sichtbar bei aktiver Stimme");
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    check(stage.testNnEnvelopeVisible(), "V2 NN-k64 sichtbar bei aktiver Stimme");
#endif

    /* Release all notes while the mic keeps singing. */
    PL_MidiInEvent noteOff {};
    noteOff.sampleOffset = 0;
    noteOff.type = PL_MIDIIN_NOTE_OFF;
    noteOff.channel = 1;
    noteOff.note = 64;

    bool drained = false;
    for (int b = 0; b < 400 && !drained; ++b)
    {
        pushBlocks(rig, synth, 1, 220.0f, 750.0f, 150.0f, 0.0f, 0.18f,
                   (b == 0) ? &noteOff : nullptr, (b == 0) ? 1 : 0);
        if (rig.ui().activeVoices == 0)
            drained = true;
    }
    check(drained, "V2 alle Stimmen abgebaut (activeVoices == 0)");
    ui = rig.ui();
    check(ui.voiced != 0 && ui.f0 > 0.0f,
          "V2 Mikrofon singt weiter (voiced != 0)");

    for (int f = 0; f < 90; ++f)
    {
        pushBlocks(rig, synth, 4, 220.0f, 750.0f, 150.0f, 0.0f, 0.18f,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }
    check(!stage.testSrcEnvelopeVisible(),
          "V2 Src-k64 weich auf den Boden ausgeblendet");
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    check(!stage.testNnEnvelopeVisible(),
          "V2 NN-k64 weich auf den Boden ausgeblendet");
#endif

    /* FREE mode keeps exactly one voice and brings the curve back. */
    rig.setParam(PL_PARAM_PITCH_SOURCE, 0.0f);
    rig.forceReady();
    for (int f = 0; f < 40; ++f)
    {
        pushBlocks(rig, synth, 4, 220.0f, 750.0f, 150.0f, 0.0f, 0.18f,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }
    check(rig.ui().activeVoices >= 1, "V2 FREE-Modus: eine aktive Stimme");
    check(stage.testSrcEnvelopeVisible(),
          "V2 Src-k64 im FREE-Modus wieder sichtbar");
}

/* ------------------------------------------------------------------ */
/* V3 - Phase Vocoder cepstrum envelope (UI thread)                  */
/* ------------------------------------------------------------------ */
void testV3VocoderCepstrum()
{
    std::printf("V3 - Phase-Vocoder Cepstrum-Huelle (UI-Thread)\n");

    InstanceRig rig;
    rig.setParam(PL_PARAM_PITCH_SOURCE, 0.0f);   /* FREE */
    rig.setParam(PL_PARAM_ENGINE_MOTOR, 0.0f);   /* Phase Vocoder */
    rig.setParam(PL_PARAM_FORMANT_MODE, 1.0f);   /* Preserve */
    rig.setParam(PL_PARAM_FORMANT_MODEL, 1.0f);
    rig.setParam(PL_PARAM_DRY_WET, 100.0f);
    rig.forceReady();

    VowelSynth synth;
    pushBlocks(rig, synth, 60, 220.0f, 800.0f, 150.0f, 4200.0f, 0.18f,
               nullptr, 0);
    check(rig.ui().activeVoices >= 1, "V3 FREE-Modus: aktive Stimme");

    pldpf::DpfVizStage stage;
    stage.setTab(pldpf::DpfVizStage::TabSpectrum);

    for (int f = 0; f < 12; ++f)
    {
        pushBlocks(rig, synth, 4, 220.0f, 800.0f, 150.0f, 4200.0f, 0.18f,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }

    check(stage.testSrcEnvelopeVisible(), "V3 Cepstrum-Huelle sichtbar");
    check(!stage.testNnEnvelopeVisible(), "V3 keine NN-Kurve im Vocoder");

    const float* env = stage.testEnvSrcSm();
    const float* spec = stage.testSpecInSm();
    const int bLo = binForHz(600.0f);
    const int bHi = binForHz(1000.0f);
    const int bHighLo = binForHz(3500.0f);
    const int bHighHi = binForHz(4500.0f);
    const float envPeak = bandMax(env, bLo, bHi);
    const float envHigh = bandMax(env, bHighLo, bHighHi);
    const float specPeak = bandMax(spec, bLo, bHi);

    std::printf("  (V3 envPeak %.1f dBFS, envHigh %.1f dBFS, specPeak %.1f dBFS)\n",
                static_cast<double>(envPeak), static_cast<double>(envHigh),
                static_cast<double>(specPeak));

    check(std::isfinite(envPeak) && envPeak > -45.0f,
          "V3 Formantspitze ~800 Hz endlich und > -45 dBFS");
    check(envPeak - envHigh > 12.0f,
          "V3 Formantspitze liegt > 12 dB ueber 4000 Hz");
    check(std::fabs(envPeak - specPeak) <= 12.0f,
          "V3 Cepstrum-Huelle folgt der Eingangsspitze (<= 12 dB)");

    /* Remove / Flatten also runs the cepstrum estimator. */
    rig.setParam(PL_PARAM_FORMANT_MODE, 2.0f);
    rig.serviceN(4);
    for (int f = 0; f < 10; ++f)
    {
        pushBlocks(rig, synth, 4, 220.0f, 800.0f, 150.0f, 4200.0f, 0.18f,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }
    check(stage.testSrcEnvelopeVisible(), "V3 Remove: Cepstrum-Huelle sichtbar");

    /* Ignore mode fades the envelope out. */
    rig.setParam(PL_PARAM_FORMANT_MODE, 0.0f);
    rig.serviceN(4);
    for (int f = 0; f < 90; ++f)
    {
        pushBlocks(rig, synth, 4, 220.0f, 800.0f, 150.0f, 4200.0f, 0.18f,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }
    check(!stage.testSrcEnvelopeVisible(), "V3 Ignore: Huelle ausgeblendet");

    /* Preserve + silence fades the envelope out. */
    rig.setParam(PL_PARAM_FORMANT_MODE, 1.0f);
    rig.serviceN(4);
    for (int f = 0; f < 90; ++f)
    {
        pushBlocks(rig, synth, 4, 220.0f, 800.0f, 150.0f, 4200.0f, 0.0f,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }
    check(!stage.testSrcEnvelopeVisible(),
          "V3 Stille: Huelle ausgeblendet (kein Geisterbild)");

    /* MIDI Poly without a held note: activeVoices == 0, live signal. */
    rig.setParam(PL_PARAM_PITCH_SOURCE, 3.0f);
    rig.forceReady();
    for (int f = 0; f < 90; ++f)
    {
        pushBlocks(rig, synth, 4, 220.0f, 800.0f, 150.0f, 4200.0f, 0.18f,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }
    check(rig.ui().activeVoices == 0, "V3 MIDI Poly ohne Note: activeVoices == 0");
    check(!stage.testSrcEnvelopeVisible(),
          "V3 MIDI Poly ohne Note: Huelle ausgeblendet");
}

/* ------------------------------------------------------------------ */
/* V3b - Phase Vocoder cepstrum at G4 (WP-90b)                        */
/* ------------------------------------------------------------------ */
void testV3bVocoderHighPitchCepstrum()
{
    std::printf("V3b - Phase-Vocoder Cepstrum bei G4 (398 Hz)\n");

    InstanceRig rig;
    rig.setParam(PL_PARAM_PITCH_SOURCE, 0.0f);   /* FREE */
    rig.setParam(PL_PARAM_ENGINE_MOTOR, 0.0f);   /* Phase Vocoder */
    rig.setParam(PL_PARAM_FORMANT_MODE, 1.0f);   /* Preserve */
    rig.setParam(PL_PARAM_FORMANT_MODEL, 1.0f);
    rig.setParam(PL_PARAM_DRY_WET, 100.0f);
    rig.forceReady();

    VowelSynth synth;
    pushBlocks(rig, synth, 80, 398.0f, 800.0f, 150.0f, 4200.0f, 0.18f,
               nullptr, 0);

    pldpf::DpfVizStage stage;
    stage.setTab(pldpf::DpfVizStage::TabSpectrum);

    for (int f = 0; f < 20; ++f)
    {
        pushBlocks(rig, synth, 4, 398.0f, 800.0f, 150.0f, 4200.0f, 0.18f,
                   nullptr, 0);
        renderFrame(stage, rig.host, ImVec2(4.0f, 4.0f), false, kDt);
    }

    const PL_UiState ui = rig.ui();
    check(ui.voiced != 0 && std::fabs(ui.f0 - 398.0f) < 20.0f,
          "V3b Detection: voiced ~398 Hz");
    check(stage.testSrcEnvelopeVisible(), "V3b Cepstrum-Huelle sichtbar");

    const float* env = stage.testEnvSrcSm();
    const float ePeak = env[binForHz(398.0f)];
    const float eMid  = env[binForHz(597.0f)];
    std::printf("  (V3b env 398 Hz %.1f dBFS, 597 Hz %.1f dBFS)\n",
                static_cast<double>(ePeak), static_cast<double>(eMid));
    check(std::isfinite(ePeak) && std::isfinite(eMid),
          "V3b Huelle endlich");
    check(ePeak - eMid < 8.0f,
          "V3b kein tiefes Tal zwischen 398 und 796 Hz (< 8 dB)");
}

/* ------------------------------------------------------------------ */
/* V4 - Pitch Min/Max overlay geometry (WP-91)                       */
/* ------------------------------------------------------------------ */
void testV4PitchBounds()
{
    std::printf("V4 - Pitch-Min/Max-Overlay-Geometrie\n");

    const auto b = pldpf::DpfVizStage::computePitchBounds(55.0f, 1200.0f, 440.0f);
    const float expMinMidi = 69.0f + 12.0f * std::log2(55.0f / 440.0f);
    const float expMaxMidi = 69.0f + 12.0f * std::log2(1200.0f / 440.0f);
    check(b.valid, "V4 Gueltigkeit (55..1200 Hz)");
    check(b.minHz >= kFMin && b.maxHz <= kFMax && b.minHz < b.maxHz,
          "V4 Klemmen auf die sichtbare Achse");
    check(std::fabs(b.minMidi - expMinMidi) < 1.0e-3f, "V4 Min-MIDI 55 Hz");
    check(std::fabs(b.maxMidi - expMaxMidi) < 1.0e-3f, "V4 Max-MIDI 1200 Hz");
    check(b.minMidi < b.maxMidi, "V4 MIDI-Reihenfolge monoton");
    check(b.minFrac >= 0.0f && b.maxFrac <= 1.0f && b.minFrac < b.maxFrac,
          "V4 Achsen-Fraktionen monoton und im Plot");

    const auto b2 = pldpf::DpfVizStage::computePitchBounds(80.0f, 4000.0f, 440.0f);
    check(b2.minFrac > b.minFrac && b2.maxFrac > b.maxFrac,
          "V4 Overlay folgt Parameteraenderung (80..4000 Hz)");
    check(b2.minMidi < b2.maxMidi, "V4 MIDI-Reihenfolge nach Aenderung");

    const auto edge = pldpf::DpfVizStage::computePitchBounds(5.0f, 20000.0f, 0.0f);
    check(edge.minHz == kFMin && edge.maxHz == kFMax,
          "V4 Randklemmen 40..16000 Hz, A4-Fallback 440 Hz");
    check(edge.minMidi < edge.maxMidi
              && std::fabs(edge.minFrac) < 1.0e-6f
              && std::fabs(edge.maxFrac - 1.0f) < 1.0e-6f,
          "V4 Rand-Monotonie und volle Achse");

    const auto rev = pldpf::DpfVizStage::computePitchBounds(4000.0f, 80.0f, 440.0f);
    check(rev.minHz == 80.0f && rev.maxHz == 4000.0f && rev.minMidi < rev.maxMidi,
          "V4 vertauschte Grenzen werden geordnet");

    /* The overlay adds no ImGui item and must not steal the split drag. */
    MockHost host;
    host.params[PL_PARAM_ENGINE_MOTOR] = 4.0f;
    host.params[PL_PARAM_MULTIRES_SPLIT_HZ] = 1200.0f;
    host.params[PL_PARAM_PITCH_MIN_HZ] = 55.0f;
    host.params[PL_PARAM_PITCH_MAX_HZ] = 1200.0f;

    pldpf::DpfVizStage stage;
    stage.setTab(pldpf::DpfVizStage::TabSpectrum);
    renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
    const float yMid = kPlotY + 0.5f * kPlotH;
    renderFrame(stage, host, ImVec2(freqToX(1200.0f), yMid), true, kDt);
    check(stage.testIsSplitDragging(),
          "V4 Multi-Res-Split-Drag trotz Overlay startbar");
    renderFrame(stage, host, ImVec2(freqToX(1200.0f), yMid), false, kDt);

    stage.setTab(pldpf::DpfVizStage::TabPitch);
    renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
    check(true, "V4 Pitch-Tab rendert mit Min/Max-Grenzen");
}

/* ------------------------------------------------------------------ */
/* V5 - Live Formant Depth, Shift & Multi-Voice Corridor (WP-101)     */
/* ------------------------------------------------------------------ */
void testV5FormantDepthShiftAndCorridor()
{
    std::printf("V5 - Target-Kurve, Formant Depth/Shift & Korridor\n");

    /* ---- V5a: LPC (PSOLA), +7 st ---- */
    {
        InstanceRig rig;
        rig.setParam(PL_PARAM_PITCH_SOURCE, 0.0f);   /* FREE */
        rig.setParam(PL_PARAM_ENGINE_MOTOR, 1.0f);   /* PSOLA */
        rig.setParam(PL_PARAM_PITCH_SEMITONES, 7.0f);
        rig.setParam(PL_PARAM_FORMANT_MODE, 1.0f);   /* Preserve */
        rig.setParam(PL_PARAM_FORMANT_MIX, 100.0f);
        rig.setParam(PL_PARAM_FORMANT_SHIFT, 100.0f);
        rig.setParam(PL_PARAM_DRY_WET, 100.0f);
        rig.forceReady();

        VowelSynth synth;
        synth.flatTilt = true;   /* formant hump is the envelope maximum */
        pushBlocks(rig, synth, 40, 220.0f, 800.0f, 150.0f, 0.0f, 0.18f,
                   nullptr, 0);

        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabSpectrum);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);

        check(stage.testTargetEnvelopeVisible(), "V5a Target sichtbar (LPC)");
        check(!stage.testSpreadBandVisible(),
              "V5c Einzelstimme ohne Spread: kein Korridor");

        float t100[1025] = {};
        float s100[1025] = {};
        std::memcpy(t100, stage.testEnvTargetSm(), sizeof(t100));
        std::memcpy(s100, stage.testEnvSrcSm(), sizeof(s100));

        rig.setParam(PL_PARAM_FORMANT_MIX, 20.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        float t20[1025] = {};
        std::memcpy(t20, stage.testEnvTargetSm(), sizeof(t20));

        rig.setParam(PL_PARAM_FORMANT_MIX, 0.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        float t0[1025] = {};
        std::memcpy(t0, stage.testEnvTargetSm(), sizeof(t0));

        const float std100 = bandStd(t100, 150.0f, 4500.0f);
        const float std20  = bandStd(t20, 150.0f, 4500.0f);
        const float std0   = bandStd(t0, 150.0f, 4500.0f);
        const float srcNow = bandStd(stage.testEnvSrcSm(), 150.0f, 4500.0f);
        std::printf("  (V5a Depth 100/20/0 std = %.1f/%.1f/%.1f, Src %.1f dB)\n",
                    static_cast<double>(std100), static_cast<double>(std20),
                    static_cast<double>(std0), static_cast<double>(srcNow));
        check(std100 > std20 + 1.0f && std20 > std0 + 1.0f,
              "V5a Depth 100->20->0 senkt Target-Dynamik strikt");
        check(std::fabs(srcNow - bandStd(s100, 150.0f, 4500.0f)) < 2.0f,
              "V5a Src-k64 bleibt beim Depth-Sweep unveraendert");

        /* Shift sweep at Depth 100 %: Target peak moves up, Src stays. */
        rig.setParam(PL_PARAM_FORMANT_MIX, 100.0f);
        rig.setParam(PL_PARAM_FORMANT_SHIFT, 100.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        const float tShift100 = peakHzInBand(stage.testEnvTargetSm(), 400.0f,
                                             1800.0f);
        const float sShift100 = peakHzInBand(stage.testEnvSrcSm(), 400.0f,
                                             1800.0f);

        rig.setParam(PL_PARAM_FORMANT_SHIFT, 0.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        const float tShift0 = peakHzInBand(stage.testEnvTargetSm(), 400.0f,
                                           1800.0f);
        const float sShift0 = peakHzInBand(stage.testEnvSrcSm(), 400.0f,
                                           1800.0f);
        std::printf("  (V5a Target-Spitze Shift 100/0 %% = %.0f/%.0f Hz, "
                    "Src %.0f/%.0f Hz)\n",
                    static_cast<double>(tShift100),
                    static_cast<double>(tShift0),
                    static_cast<double>(sShift100),
                    static_cast<double>(sShift0));
        check(tShift0 > tShift100 + 250.0f,
              "V5a Shift 100->0 verschiebt Target-Spitze nach oben (> 250 Hz)");
        /* The Src curve is the measured input envelope and must not follow
         * the Shift; its absolute hump sits slightly below 800 Hz because the
         * LPC envelope still carries the glottal tilt. */
        check(std::fabs(sShift100 - sShift0) < 50.0f
                  && sShift100 > 400.0f && sShift100 < 1000.0f,
              "V5a Src-k64-Spitze bleibt beim Shift-Sweep verankert");

        /* Flatten: Depth 100 % -> flat, Depth 0 % -> matches Src. */
        rig.setParam(PL_PARAM_FORMANT_MODE, 2.0f);   /* Flatten */
        rig.setParam(PL_PARAM_FORMANT_SHIFT, 100.0f);
        rig.setParam(PL_PARAM_FORMANT_MIX, 100.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        const float flat100 = bandStd(stage.testEnvTargetSm(), 150.0f, 4500.0f);

        rig.setParam(PL_PARAM_FORMANT_MIX, 0.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        const float flatDiff = meanAbsDiff(stage.testEnvTargetSm(),
                                           stage.testEnvSrcSm(),
                                           150.0f, 4500.0f);
        std::printf("  (V5a Flatten Depth 100 %% std = %.1f dB, Depth 0 %% "
                    "Diff zu Src = %.1f dB)\n",
                    static_cast<double>(flat100),
                    static_cast<double>(flatDiff));
        check(flat100 < 2.0f, "V5a Flatten Depth 100 % ist nahezu flach");
        check(flatDiff < 2.0f, "V5a Flatten Depth 0 % entspricht Src-k64");
    }

    /* ---- V5b: Phase Vocoder, +7 st ---- */
    {
        InstanceRig rig;
        rig.setParam(PL_PARAM_PITCH_SOURCE, 0.0f);   /* FREE */
        rig.setParam(PL_PARAM_ENGINE_MOTOR, 0.0f);   /* Phase Vocoder */
        rig.setParam(PL_PARAM_PITCH_SEMITONES, 7.0f);
        rig.setParam(PL_PARAM_FORMANT_MODE, 1.0f);   /* Preserve */
        rig.setParam(PL_PARAM_FORMANT_MIX, 100.0f);
        rig.setParam(PL_PARAM_FORMANT_SHIFT, 100.0f);
        rig.setParam(PL_PARAM_DRY_WET, 100.0f);
        rig.forceReady();

        VowelSynth synth;
        pushBlocks(rig, synth, 60, 220.0f, 800.0f, 150.0f, 0.0f, 0.18f,
                   nullptr, 0);

        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabSpectrum);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);

        check(stage.testTargetEnvelopeVisible(), "V5b Target sichtbar (Vocoder)");
        check(!stage.testNnEnvelopeVisible(),
              "V5b keine NN-Kurve im Vocoder");

        float t100[1025] = {};
        std::memcpy(t100, stage.testEnvTargetSm(), sizeof(t100));

        rig.setParam(PL_PARAM_FORMANT_MIX, 20.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        float t20[1025] = {};
        std::memcpy(t20, stage.testEnvTargetSm(), sizeof(t20));

        rig.setParam(PL_PARAM_FORMANT_MIX, 0.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        float t0[1025] = {};
        std::memcpy(t0, stage.testEnvTargetSm(), sizeof(t0));

        const float std100 = bandStd(t100, 150.0f, 4500.0f);
        const float std20  = bandStd(t20, 150.0f, 4500.0f);
        const float std0   = bandStd(t0, 150.0f, 4500.0f);
        std::printf("  (V5b Depth 100/20/0 std = %.1f/%.1f/%.1f dB)\n",
                    static_cast<double>(std100), static_cast<double>(std20),
                    static_cast<double>(std0));
        check(std100 > std20 + 1.0f && std20 > std0 + 1.0f,
              "V5b Depth 100->20->0 senkt Target-Dynamik strikt");

        /* Shift sweep: Target peak moves, Cepstrum stays anchored. */
        rig.setParam(PL_PARAM_FORMANT_MIX, 100.0f);
        rig.setParam(PL_PARAM_FORMANT_SHIFT, 100.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        const float tShift100 = peakHzInBand(stage.testEnvTargetSm(), 400.0f,
                                             1800.0f);
        const float cep100 = peakHzInBand(stage.testEnvSrcSm(), 400.0f,
                                          1800.0f);

        rig.setParam(PL_PARAM_FORMANT_SHIFT, 0.0f);
        rig.serviceN(4);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        const float tShift0 = peakHzInBand(stage.testEnvTargetSm(), 400.0f,
                                           1800.0f);
        const float cep0 = peakHzInBand(stage.testEnvSrcSm(), 400.0f, 1800.0f);
        std::printf("  (V5b Target-Spitze Shift 100/0 %% = %.0f/%.0f Hz, "
                    "Cepstrum %.0f/%.0f Hz)\n",
                    static_cast<double>(tShift100),
                    static_cast<double>(tShift0),
                    static_cast<double>(cep100), static_cast<double>(cep0));
        check(tShift0 > tShift100 + 200.0f,
              "V5b Shift 100->0 verschiebt Target-Spitze nach oben");
        check(std::fabs(cep100 - cep0) < 120.0f,
              "V5b Cepstrum-Huelle bleibt verankert");
    }

    /* ---- V5c: Multi-Voice Formant Corridor (MIDI Poly + Humanize) ---- */
    {
        InstanceRig rig;
        rig.setParam(PL_PARAM_PITCH_SOURCE, 3.0f);      /* MIDI Poly */
        rig.setParam(PL_PARAM_ENGINE_MOTOR, 3.0f);      /* WSOLA/LPC */
        rig.setParam(PL_PARAM_FORMANT_MODE, 1.0f);      /* Preserve */
        rig.setParam(PL_PARAM_FORMANT_MIX, 100.0f);
        rig.setParam(PL_PARAM_FORMANT_SHIFT, 100.0f);
        rig.setParam(PL_PARAM_HUMANIZE_AMOUNT, 100.0f);
        rig.setParam(PL_PARAM_HUMANIZE_FORMANT_SPREAD, 25.0f);
        rig.setParam(PL_PARAM_DRY_WET, 100.0f);
        rig.forceReady();

        PL_MidiInEvent notes[3] = {};
        const int noteNums[3] = { 60, 64, 67 };
        for (int i = 0; i < 3; ++i)
        {
            notes[i].sampleOffset = 0;
            notes[i].type = PL_MIDIIN_NOTE_ON;
            notes[i].channel = 1;
            notes[i].note = noteNums[i];
            notes[i].velocity = 100;
        }

        VowelSynth synth;
        pushBlocks(rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f, 0.18f,
                   nullptr, 0);
        pushBlocks(rig, synth, 90, 220.0f, 800.0f, 150.0f, 0.0f, 0.18f,
                   notes, 3);

        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabSpectrum);
        settleFrames(stage, rig, synth, 40, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);

        const PL_UiState ui = rig.ui();
        check(ui.activeVoices >= 2, "V5c mehrere Stimmen aktiv");

        bool spreadVisible = stage.testSpreadBandVisible();
        float width = 0.0f;
        if (spreadVisible)
            for (int b = binForHz(100.0f); b <= binForHz(4500.0f); ++b)
                width = std::max(width,
                                 stage.testEnvBandHiSm()[b]
                                     - stage.testEnvBandLoSm()[b]);
        std::printf("  (V5c Korridor sichtbar = %d, Breite = %.1f dB)\n",
                    spreadVisible ? 1 : 0, static_cast<double>(width));
        check(spreadVisible,
              "V5c Multi-Voice + Spread: Korridor sichtbar");
        check(width > 2.0f, "V5c Korridor messbar breit (> 2 dB)");
        if (spreadVisible)
        {
            bool ordered = true;
            for (int b = binForHz(100.0f); b <= binForHz(4500.0f); ++b)
                if (stage.testEnvBandHiSm()[b] < stage.testEnvBandLoSm()[b])
                    ordered = false;
            check(ordered, "V5c Korridor oben >= unten ueber alle Bins");
        }
    }
}

/* ------------------------------------------------------------------ */
/* V7 - Voice Character tilt in the Flat target (WP-110)             */
/* ------------------------------------------------------------------ */
void testV7VoiceCharacterTiltFlat()
{
    std::printf("V7 - Voice Character Tilt im Flat-Target (WSOLA)\n");

    auto renderTarget = [](float semis, float vcPct, float humPct,
                           float* outTarget) -> bool
    {
        InstanceRig rig;
        rig.setParam(PL_PARAM_PITCH_SOURCE, 0.0f);   /* FREE */
        rig.setParam(PL_PARAM_ENGINE_MOTOR, 3.0f);   /* WSOLA */
        rig.setParam(PL_PARAM_PITCH_SEMITONES, semis);
        rig.setParam(PL_PARAM_FORMANT_MODE, 2.0f);   /* Flat */
        rig.setParam(PL_PARAM_FORMANT_MIX, 100.0f);
        rig.setParam(PL_PARAM_FORMANT_SHIFT, 100.0f);
        rig.setParam(PL_PARAM_DRY_WET, 100.0f);
        rig.setParam(PL_PARAM_HUMANIZE_AMOUNT, humPct);
        rig.setParam(PL_PARAM_VOICE_CHARACTER, vcPct);
        rig.forceReady();

        VowelSynth synth;
        pushBlocks(rig, synth, 40, 220.0f, 800.0f, 150.0f, 0.0f, 0.18f,
                   nullptr, 0);
        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabSpectrum);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        if (!stage.testTargetEnvelopeVisible())
            return false;
        std::memcpy(outTarget, stage.testEnvTargetSm(),
                    sizeof(float) * 1025u);
        return true;
    };

    float tH0[1025] = {};
    float tH100[1025] = {};
    float tL0[1025] = {};
    float tL100[1025] = {};
    float tHumOff[1025] = {};
    const bool visH0 = renderTarget(12.0f, 0.0f, 100.0f, tH0);
    const bool visH100 = renderTarget(12.0f, 100.0f, 100.0f, tH100);
    const bool visL0 = renderTarget(-12.0f, 0.0f, 100.0f, tL0);
    const bool visL100 = renderTarget(-12.0f, 100.0f, 100.0f, tL100);
    /* WP-110b: Humanize Amount = 0 % koppelt Voice Character ab. */
    const bool visHumOff = renderTarget(12.0f, 100.0f, 0.0f, tHumOff);
    check(visH0 && visH100 && visL0 && visL100 && visHumOff,
          "V7 Target in Flat sichtbar (0 % und 100 %)");

    float dH[1025] = {};
    float dL[1025] = {};
    for (int b = 0; b < 1025; ++b)
    {
        dH[b] = tH100[b] - tH0[b];
        dL[b] = tL100[b] - tL0[b];
    }
    const float flatStd = bandStd(tH0, 150.0f, 4500.0f);
    const float downDelta = bandMean(dH, 2500.0f, 5000.0f)
                          - bandMean(dH, 150.0f, 400.0f);
    const float upDelta = bandMean(dL, 2500.0f, 5000.0f)
                        - bandMean(dL, 150.0f, 400.0f);
    std::printf("  (V7 Flat 0%% std = %.2f dB | +12st tilt = %+.2f dB | "
                "-12st tilt = %+.2f dB)\n",
                static_cast<double>(flatStd),
                static_cast<double>(downDelta),
                static_cast<double>(upDelta));
    float humOffMaxDiff = 0.0f;
    for (int b = 0; b < 1025; ++b)
        humOffMaxDiff = std::max(humOffMaxDiff,
                                 std::fabs(tHumOff[b] - tH0[b]));
    const float humOffStd = bandStd(tHumOff, 150.0f, 4500.0f);
    std::printf("  (V7 Humanize=0/VC=100: std = %.2f dB, maxDiff = %.3f dB)\n",
                static_cast<double>(humOffStd),
                static_cast<double>(humOffMaxDiff));
    check(flatStd < 2.0f, "V7 Flat 0 % Target ist flach");
    check(downDelta < -2.0f,
          "V7 hoher Ziel-F0: Target tiltet sichtbar nach unten");
    check(upDelta > 1.0f,
          "V7 tiefer Ziel-F0: Target tiltet sichtbar nach oben");
    check(humOffStd < 2.0f && humOffMaxDiff < 0.05f,
          "V7 Humanize=0 %: Voice Character hat keinen Tilt");
}

/* ------------------------------------------------------------------ */
/* V8 - Voice Character tilt in the Phase Vocoder target (WP-113)    */
/* ------------------------------------------------------------------ */
void testV8VoiceCharacterTiltVocoder()
{
    std::printf("V8 - Voice Character Tilt im Phase-Vocoder-Target\n");

    auto renderTarget = [](float semis, float vcPct, float humPct,
                           float fmode, float* outTarget) -> bool
    {
        InstanceRig rig;
        rig.setParam(PL_PARAM_PITCH_SOURCE, 0.0f);   /* FREE */
        rig.setParam(PL_PARAM_ENGINE_MOTOR, 0.0f);   /* Phase Vocoder */
        rig.setParam(PL_PARAM_PITCH_SEMITONES, semis);
        rig.setParam(PL_PARAM_FORMANT_MODE, fmode);  /* 1 Preserve, 2 Flat */
        rig.setParam(PL_PARAM_FORMANT_MIX, 100.0f);
        rig.setParam(PL_PARAM_FORMANT_SHIFT, 100.0f);
        rig.setParam(PL_PARAM_DRY_WET, 100.0f);
        rig.setParam(PL_PARAM_HUMANIZE_AMOUNT, humPct);
        rig.setParam(PL_PARAM_VOICE_CHARACTER, vcPct);
        rig.forceReady();

        VowelSynth synth;
        pushBlocks(rig, synth, 40, 220.0f, 800.0f, 150.0f, 0.0f, 0.18f,
                   nullptr, 0);
        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabSpectrum);
        settleFrames(stage, rig, synth, 30, 220.0f, 800.0f, 150.0f, 0.0f,
                     0.18f);
        if (!stage.testTargetEnvelopeVisible())
            return false;
        std::memcpy(outTarget, stage.testEnvTargetSm(),
                    sizeof(float) * 1025u);
        return true;
    };

    const float modes[2] = { 2.0f, 1.0f };  /* Flat, Preserve */
    const char* names[2] = { "Flat", "Preserve" };
    for (int k = 0; k < 2; ++k)
    {
        float tH0[1025] = {};
        float tH100[1025] = {};
        float tL0[1025] = {};
        float tL100[1025] = {};
        float tHumOff[1025] = {};
        const bool visH0 = renderTarget(12.0f, 0.0f, 100.0f, modes[k], tH0);
        const bool visH100 = renderTarget(12.0f, 100.0f, 100.0f, modes[k],
                                          tH100);
        const bool visL0 = renderTarget(-12.0f, 0.0f, 100.0f, modes[k], tL0);
        const bool visL100 = renderTarget(-12.0f, 100.0f, 100.0f, modes[k],
                                          tL100);
        const bool visHumOff = renderTarget(12.0f, 100.0f, 0.0f, modes[k],
                                            tHumOff);
        check(visH0 && visH100 && visL0 && visL100 && visHumOff,
              "V8 Target im Phase Vocoder sichtbar (0 % und 100 %)");

        float dH[1025] = {};
        float dL[1025] = {};
        for (int b = 0; b < 1025; ++b)
        {
            dH[b] = tH100[b] - tH0[b];
            dL[b] = tL100[b] - tL0[b];
        }
        const float downDelta = bandMean(dH, 2500.0f, 5000.0f)
                              - bandMean(dH, 150.0f, 400.0f);
        const float upDelta = bandMean(dL, 2500.0f, 5000.0f)
                            - bandMean(dL, 150.0f, 400.0f);
        float humOffMaxDiff = 0.0f;
        for (int b = 0; b < 1025; ++b)
            humOffMaxDiff = std::max(humOffMaxDiff,
                                     std::fabs(tHumOff[b] - tH0[b]));
        std::printf("  (V8 %s: +12st tilt = %+.2f dB | -12st tilt = %+.2f dB "
                    "| Humanize=0 maxDiff = %.3f dB)\n",
                    names[k], static_cast<double>(downDelta),
                    static_cast<double>(upDelta),
                    static_cast<double>(humOffMaxDiff));
        check(downDelta < -2.0f,
              "V8 hoher Ziel-F0: Phase-Vocoder-Target tiltet nach unten");
        check(upDelta > 1.0f,
              "V8 tiefer Ziel-F0: Phase-Vocoder-Target tiltet nach oben");
        check(humOffMaxDiff < 0.05f,
              "V8 Humanize=0 %: Voice Character hat keinen Tilt");
    }
}

/* ------------------------------------------------------------------ */
/* V9 - Piano-Roll Freeze Visualization (WP-114d)                     */
/* ------------------------------------------------------------------ */
void testV9FreezePianoRoll()
{
    std::printf("V9 - Piano-Roll Freeze: eingefrorene Quelle + Output-Track\n");

    pldpf::DpfVizStage stage;
    MockHost host;
    stage.setTab(pldpf::DpfVizStage::TabPitch);

    PL_UiState ui {};
    ui.freezeState = PL_FREEZE_STATE_FROZEN;
    ui.freezeCapturedF0 = 220.0f;   /* A3 */
    ui.f0 = 0.0f;
    ui.voiced = 0;                  /* silent live mic */
    ui.activeVoices = 1;
    ui.voiceState[0] = PL_VOICE_ACTIVE;
    ui.voiceNote[0] = 57;
    ui.voiceFactor[0] = 1.5f;       /* 220 Hz * 1.5 = 330 Hz (E4) */

    stage.testPushHistoryFromUi(ui, 440.0f);
    check(stage.testLastFreezeActive() == 1,
          "V9 Freeze aktiv wird erfasst");
    check(std::fabs(stage.testLastFreezeF0() - 220.0f) < 0.01f,
          "V9 Freeze-Quellton 220 Hz (A3) gespeichert");
    const float outMidi = stage.testLastVoiceOutMidi(0);
    check(std::fabs(outMidi - 64.0f) < 0.05f,
          "V9 Ausgabe-Track 330 Hz (E4) trotz stillem Live-Mikro");

    /* Exercise the draw path with a dt below the 60 Hz history sampler. */
    renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, 0.005f);
    check(stage.testLastFreezeActive() == 1
              && std::fabs(stage.testLastVoiceOutMidi(0) - 64.0f) < 0.05f,
          "V9 Draw-Pfad zeichnet Frost-Linie und 330-Hz-Voice-Track");

    /* Live In singing another pitch must not move the audible output track. */
    ui.voiced = 1;
    ui.f0 = 440.0f;
    stage.testPushHistoryFromUi(ui, 440.0f);
    check(std::fabs(stage.testLastVoiceOutMidi(0) - 64.0f) < 0.05f,
          "V9 Live-In-Gesang aendert den gehoerten Freeze-Output nicht");
}

/* ------------------------------------------------------------------ */
/* V10 - WP-120: Offline-Bounce pausiert Analyzer & Split-Drag       */
/* ------------------------------------------------------------------ */
void testV10OfflineBouncePause()
{
    std::printf("V10 - Offline-Bounce pausiert Analyzer & Split-Drag\n");

    MockHost host;
    host.params[PL_PARAM_ENGINE_MOTOR] = 4.0f; /* Multi-Res */
    host.params[PL_PARAM_MULTIRES_SPLIT_HZ] = 1200.0f;
    host.nowNs = 1000000000LL;

    pldpf::DpfVizStage stage;
    stage.setTab(pldpf::DpfVizStage::TabSpectrum);

    const int splitId = static_cast<int>(PL_PARAM_MULTIRES_SPLIT_HZ);
    const float yMid = kPlotY + 0.5f * kPlotH;
    const float x1200 = freqToX(1200.0f);

    std::vector<float> in(static_cast<size_t>(kBlock));
    std::vector<float> out(static_cast<size_t>(kBlock));
    auto pushTone = [&](float amp, double freq) {
        const double inc = 2.0 * M_PI * freq / 48000.0;
        for (int i = 0; i < kBlock; ++i) {
            const float s = amp * static_cast<float>(std::sin(inc * static_cast<double>(i)));
            in[static_cast<size_t>(i)] = s;
            out[static_cast<size_t>(i)] = s;
        }
        host.bridge.pushAnalysis(in.data(), out.data(), kBlock);
    };

    /* Prime the analyzer ring (> 10240 samples) and settle the FFT. */
    for (int b = 0; b < 60; ++b)
        pushTone(0.30f, 375.0);
    for (int f = 0; f < 12; ++f) {
        pushTone(0.30f, 375.0);
        renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
    }
    bool specLive = false;
    for (int b = 0; b < 1025; ++b)
        if (stage.testSpecInSm()[b] > -80.0f) specLive = true;
    check(specLive, "V10 Spektrum vor dem Bounce befuellt");
    check(stage.testHistCount() > 0, "V10 History vor dem Bounce befuellt");

    /* Start a split-line drag, then snapshot the paused state. */
    pushTone(0.30f, 375.0);
    renderFrame(stage, host, ImVec2(x1200, yMid), true, kDt);
    check(stage.testIsSplitDragging(), "V10 Split-Drag laeuft vor dem Bounce");
    check(host.beginEdits[splitId] == 1, "V10 ein vizBeginEdit");

    const int histBefore = stage.testHistCount();
    float specBefore[1025] = {};
    std::memcpy(specBefore, stage.testSpecInSm(), sizeof(specBefore));

    /* Offline bounce: push a loud different tone each frame so an unpaused
     * analyzer would be forced to update, and render across two tabs. */
    host.bridge.publishOfflineBounce(true, host.nowNs);
    for (int f = 0; f < 10; ++f) {
        pushTone(0.90f, 1500.0);
        if (f == 6) stage.setTab(pldpf::DpfVizStage::TabPitch);
        renderFrame(stage, host, ImVec2(x1200, yMid), true, kDt);
    }
    check(!stage.testIsSplitDragging(), "V10 Bounce beendet den Split-Drag");
    check(host.beginEdits[splitId] == host.endEdits[splitId], "V10 vizBeginEdit/vizEndEdit 1:1");
    check(stage.testHistCount() == histBefore, "V10 History-Sampler pausiert");
    check(std::memcmp(stage.testSpecInSm(), specBefore, sizeof(specBefore)) == 0,
          "V10 specInSm bit-identisch waehrend Bounce");

    /* Clearing the bounce resumes history and spectrum updates. The analyzer
     * reads 8192 samples behind the write cursor, so push > 8192 new samples
     * before expecting the spectrum to reflect the new tone. */
    host.bridge.publishOfflineBounce(false, host.nowNs);
    stage.setTab(pldpf::DpfVizStage::TabSpectrum);
    for (int f = 0; f < 12; ++f) {
        for (int k = 0; k < 4; ++k)
            pushTone(0.90f, 1500.0);
        renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
    }
    check(stage.testHistCount() > histBefore, "V10 History laeuft wieder");
    check(std::memcmp(stage.testSpecInSm(), specBefore, sizeof(specBefore)) != 0,
          "V10 Spektrum aktualisiert sich wieder");
}

/* ------------------------------------------------------------------ */
/* V6 - Piano-Roll vertical zoom & Auto-Fit (WP-109)                 */
/* ------------------------------------------------------------------ */
void testV6aPitchFitTarget()
{
    std::printf("V6a - Auto-Fit Zielgeometrie (computePitchFitTarget)\n");

    /* Single held note A4 (69) on a normal 168 px timeline. */
    const auto t1 = pldpf::DpfVizStage::computePitchFitTarget(
        true, 69.0f, 69.0f, true, 69.0f, 168.0f, 48.0f, 72.0f);
    check(t1.valid && t1.minSpan == 12.0f && t1.maxSpan == 84.0f,
          "V6a 168 px: minSpan 12, maxSpan 84");
    check(std::fabs((t1.hiMidi - t1.loMidi) - 12.0f) < 1.0e-4f
              && std::fabs(0.5f * (t1.loMidi + t1.hiMidi) - 69.0f) < 1.0e-3f,
          "V6a Einzelnote A4: 12 Halbtoene um 69 zentriert");

    /* Tall collapsed-deck timeline (480 px): no giant keys (> 16 px/semi). */
    const auto t2 = pldpf::DpfVizStage::computePitchFitTarget(
        true, 69.0f, 69.0f, true, 69.0f, 480.0f, 48.0f, 72.0f);
    check(t2.minSpan == 30.0f
              && std::fabs((t2.hiMidi - t2.loMidi) - 30.0f) < 1.0e-4f,
          "V6a 480 px: minSpan 30 (<= 16 px/Halbton)");

    /* Wide spread (C2..C7) on a compact 48 px timeline: pixel floor caps at
     * 48 semitones and the live centre wins. */
    const auto t3 = pldpf::DpfVizStage::computePitchFitTarget(
        true, 36.0f, 96.0f, true, 60.0f, 48.0f, 48.0f, 72.0f);
    check(t3.maxSpan == 48.0f
              && std::fabs((t3.hiMidi - t3.loMidi) - 48.0f) < 1.0e-4f,
          "V6a 48 px: maxSpan 48 (>= 1 px/Halbton)");
    check(std::fabs(0.5f * (t3.loMidi + t3.hiMidi) - 60.0f) < 1.0e-3f,
          "V6a Live-Daten: Zentrum folgt liveCenterMidi");

    /* Full C1..C8 spread on a default 168 px timeline fits all 84 semitones. */
    const auto t4 = pldpf::DpfVizStage::computePitchFitTarget(
        true, 24.0f, 108.0f, false, 0.0f, 168.0f, 48.0f, 72.0f);
    check(std::fabs((t4.hiMidi - t4.loMidi) - 84.0f) < 1.0e-4f
              && std::fabs(t4.loMidi - 24.0f) < 1.0e-3f
              && std::fabs(t4.hiMidi - 108.0f) < 1.0e-3f,
          "V6a C1..C8 auf 168 px: alle 84 Halbtoene (2 px/Halbton)");

    /* Out-of-range pitches clamp cleanly into [24, 108]. */
    const auto t5 = pldpf::DpfVizStage::computePitchFitTarget(
        true, 10.0f, 120.0f, false, 0.0f, 168.0f, 48.0f, 72.0f);
    check(t5.loMidi >= 24.0f - 1.0e-4f && t5.hiMidi <= 108.0f + 1.0e-4f
              && std::fabs((t5.hiMidi - t5.loMidi) - 84.0f) < 1.0e-4f,
          "V6a MIDI 10/120: sauber auf [24,108] geklemmt");

    /* Empty history holds the current viewport instead of jumping to C3..C5. */
    const auto t6 = pldpf::DpfVizStage::computePitchFitTarget(
        false, 0.0f, 0.0f, false, 0.0f, 168.0f, 50.0f, 74.0f);
    check(!t6.valid && std::fabs(t6.loMidi - 50.0f) < 1.0e-4f
              && std::fabs(t6.hiMidi - 74.0f) < 1.0e-4f,
          "V6a leere History: Viewport bleibt stehen");

    /* Extreme height never inverts minSpan/maxSpan. */
    const auto t7 = pldpf::DpfVizStage::computePitchFitTarget(
        true, 60.0f, 60.0f, true, 60.0f, 10000.0f, 48.0f, 72.0f);
    check(t7.minSpan <= t7.maxSpan && t7.maxSpan <= 84.0f,
          "V6a minSpan <= maxSpan <= 84 auch bei sehr hoher Timeline");
}

void testV6bPitchFitDamping()
{
    std::printf("V6b - Auto-Fit: asymmetrische Daempfung\n");

    /* Expanding outward to catch new notes is fast. */
    {
        float lo = 60.0f, hi = 72.0f;
        pldpf::DpfVizStage::stepPitchFitViewport(48.0f, 84.0f, 12.0f, 84.0f,
                                                 0.15f, &lo, &hi);
        const float frac = (60.0f - lo) / 12.0f;
        std::printf("  (V6b expand lo %.2f hi %.2f fraktion %.2f)\n",
                    static_cast<double>(lo), static_cast<double>(hi),
                    static_cast<double>(frac));
        check(frac > 0.50f,
              "V6b Oeffnen: > 50 % der Strecke in 0,15 s");
    }

    /* Contracting inward after old extremes scroll off is calm. */
    {
        float lo = 48.0f, hi = 84.0f;
        pldpf::DpfVizStage::stepPitchFitViewport(60.0f, 72.0f, 12.0f, 84.0f,
                                                 0.15f, &lo, &hi);
        const float frac = (lo - 48.0f) / 12.0f;
        std::printf("  (V6b shrink lo %.2f hi %.2f fraktion %.2f)\n",
                    static_cast<double>(lo), static_cast<double>(hi),
                    static_cast<double>(frac));
        check(frac > 0.0f && frac < 0.25f,
              "V6b Schliessen: < 25 % der Strecke in 0,15 s");
    }

    /* Inward deadband ignores sub-0.5-semitone vibrato chatter. */
    {
        float lo = 60.0f, hi = 72.0f;
        pldpf::DpfVizStage::stepPitchFitViewport(60.3f, 71.7f, 12.0f, 84.0f,
                                                 0.5f, &lo, &hi);
        check(std::fabs(lo - 60.0f) < 1.0e-5f
                  && std::fabs(hi - 72.0f) < 1.0e-5f,
              "V6b Deadband 0,5 Halbton ignoriert Zittern");
    }

    /* Invariants on every step: finite, inside [24,108], span in range. */
    {
        float lo = 48.0f, hi = 72.0f;
        const float minSpan = 30.0f;
        const float maxSpan = 48.0f;
        bool okRange = true;
        bool okSpan = true;
        bool okFinite = true;
        for (int i = 0; i < 400; ++i)
        {
            const float tlo = (i % 3 == 0) ? 20.0f
                            : ((i % 3 == 1) ? 60.0f : 100.0f);
            const float thi = tlo + ((i % 2 == 0) ? 10.0f : 40.0f);
            pldpf::DpfVizStage::stepPitchFitViewport(
                tlo, thi, minSpan, maxSpan, 1.0f / 60.0f, &lo, &hi);
            if (!std::isfinite(lo) || !std::isfinite(hi))
                okFinite = false;
            if (lo < 24.0f - 1.0e-4f || hi > 108.0f + 1.0e-4f)
                okRange = false;
            if (hi - lo < minSpan - 1.0e-3f
                || hi - lo > maxSpan + 1.0e-3f)
                okSpan = false;
        }
        check(okFinite, "V6b Viewport bleibt in jedem Schritt endlich");
        check(okRange, "V6b Grenzen [24,108] werden nie verletzt");
        check(okSpan, "V6b Spanne bleibt in [minSpan,maxSpan]");
    }
}

void testV6cPitchRollZoomHeadless()
{
    std::printf("V6c - Piano-Roll Zoom/Auto-Fit (headless ImGui)\n");

    /* Default mode is Fit; startup view rests calmly around C3..C5. */
    {
        MockHost host;
        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabPitch);
        check(stage.pitchZoomMode() == pldpf::DpfVizStage::PitchZoomFit,
              "V6c Default ist PitchZoomFit");
        check(!stage.testPitchFitInitialized(),
              "V6c Fit startet uninitialisiert");
        renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
        const float lo = stage.testPitchViewLo();
        const float hi = stage.testPitchViewHi();
        std::printf("  (V6c Start %.2f..%.2f)\n", static_cast<double>(lo),
                    static_cast<double>(hi));
        check(stage.pitchZoomMode() == pldpf::DpfVizStage::PitchZoomFit
                  && std::fabs(0.5f * (lo + hi) - 60.0f) < 0.5f
                  && lo <= 48.0f && hi >= 72.0f,
              "V6c Startansicht ruht um C3..C5 (Zentrum C4)");
    }

    /* High whistle (C7 ~2093 Hz) snaps into frame and stays there. */
    {
        MockHost host;
        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabPitch);
        for (int i = 0; i < 60; ++i)
            stage.testPushPitchSample(2093.0f, true, 0.0f, false, -1, -1.0f);
        renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
        check(stage.testPitchFitInitialized(),
              "V6c Fit initialisiert am ersten aktiven Ton");
        check(stage.testPitchViewLo() <= 96.0f
                  && stage.testPitchViewHi() >= 96.0f,
              "V6c Auto-Fit rahmt C7 (96) sauber ein");
        for (int f = 0; f < 30; ++f)
            renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
        check(stage.testPitchViewLo() <= 96.0f
                  && stage.testPitchViewHi() >= 96.0f,
              "V6c C7 bleibt nach Folge-Frames im Bild");
    }

    /* Disabled In 1 layer is ignored; MIDI C2 and Voice C3 are framed. */
    {
        MockHost host;
        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabPitch);
        stage.testSetPitchLayers(false, false, true, true);
        for (int i = 0; i < 40; ++i)
            stage.testPushPitchSample(2093.0f, true, 0.0f, false, -1, -1.0f);
        for (int i = 0; i < 40; ++i)
            stage.testPushPitchSample(0.0f, false, 0.0f, false, 36, 48.0f);
        renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
        for (int f = 0; f < 30; ++f)
            renderFrame(stage, host, ImVec2(4.0f, 4.0f), false, kDt);
        const float lo = stage.testPitchViewLo();
        const float hi = stage.testPitchViewHi();
        std::printf("  (V6c MIDI/Voices %.2f..%.2f)\n", static_cast<double>(lo),
                    static_cast<double>(hi));
        check(lo <= 36.0f && hi >= 48.0f,
              "V6c sichtbare MIDI-/Voice-Noten im Bild");
        check(hi < 96.0f,
              "V6c deaktivierte In-1-Lage (C7) wird ignoriert");
    }

    /* Fixed Full step on a compact 740x120 stage is not pixel-floor capped. */
    {
        MockHost host;
        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabPitch);
        stage.setPitchZoomMode(pldpf::DpfVizStage::PitchZoomFull);
        renderFrameSized(stage, host, ImVec2(4.0f, 4.0f), false, kDt,
                         740.0f, 120.0f);
        check(std::fabs(stage.testPitchViewLo() - 24.0f) < 1.0e-3f
                  && std::fabs(stage.testPitchViewHi() - 108.0f) < 1.0e-3f,
              "V6c Full auf 740x120 zeigt alle 84 Halbtoene");
    }

    /* Plain wheel while Fit disengages into a fixed step and scrolls. */
    {
        MockHost host;
        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabPitch);
        renderFrame(stage, host, ImVec2(640.0f, 300.0f), false, kDt);
        const float loBefore = stage.testPitchViewLo();
        renderFrameSized(stage, host, ImVec2(640.0f, 300.0f), false, kDt,
                         1280.0f, 720.0f, 1.0f, false);
        check(stage.pitchZoomMode() != pldpf::DpfVizStage::PitchZoomFit,
              "V6c Mausrad ohne Ctrl beendet Fit");
        const float span = pldpf::DpfVizStage::pitchZoomSpanSemis(
            stage.pitchZoomMode());
        check(std::fabs((stage.testPitchViewHi() - stage.testPitchViewLo())
                        - span) < 1.0e-3f,
              "V6c fixe Stufe passt zur sichtbaren Spanne");
        check(stage.testPitchViewLo() > loBefore,
              "V6c Mausrad scrollt zu hoeheren Noten");
    }

    /* Ctrl+Wheel steps Full -> 4 -> 3 -> 2 -> 1 and back, always finite. */
    {
        MockHost host;
        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabPitch);
        stage.setPitchZoomMode(pldpf::DpfVizStage::PitchZoomFull);
        renderFrame(stage, host, ImVec2(640.0f, 300.0f), false, kDt);
        const int expectIn[4] = {
            pldpf::DpfVizStage::PitchZoom4Oct,
            pldpf::DpfVizStage::PitchZoom3Oct,
            pldpf::DpfVizStage::PitchZoom2Oct,
            pldpf::DpfVizStage::PitchZoom1Oct
        };
        const int expectOut[4] = {
            pldpf::DpfVizStage::PitchZoom2Oct,
            pldpf::DpfVizStage::PitchZoom3Oct,
            pldpf::DpfVizStage::PitchZoom4Oct,
            pldpf::DpfVizStage::PitchZoomFull
        };
        bool inOk = true;
        bool outOk = true;
        bool finite = true;
        for (int i = 0; i < 4; ++i)
        {
            renderFrameSized(stage, host, ImVec2(640.0f, 300.0f), false, kDt,
                             1280.0f, 720.0f, 1.0f, true);
            if (stage.pitchZoomMode() != expectIn[i])
                inOk = false;
            if (!std::isfinite(stage.testPitchViewLo())
                || !std::isfinite(stage.testPitchViewHi()))
                finite = false;
        }
        check(inOk, "V6c Ctrl+Rad aufwaerts: Full -> 4 -> 3 -> 2 -> 1");
        for (int i = 0; i < 4; ++i)
        {
            renderFrameSized(stage, host, ImVec2(640.0f, 300.0f), false, kDt,
                             1280.0f, 720.0f, -1.0f, true);
            if (stage.pitchZoomMode() != expectOut[i])
                outOk = false;
            if (!std::isfinite(stage.testPitchViewLo())
                || !std::isfinite(stage.testPitchViewHi()))
                finite = false;
        }
        check(outOk, "V6c Ctrl+Rad abwaerts: 1 -> 2 -> 3 -> 4 -> Full");
        check(finite, "V6c Viewport bleibt endlich (kein NaN)");
    }

    /* Clicking the Fit pill re-enables PitchZoomFit without a jump. */
    {
        MockHost host;
        pldpf::DpfVizStage stage;
        stage.setTab(pldpf::DpfVizStage::TabPitch);
        stage.setPitchZoomMode(pldpf::DpfVizStage::PitchZoom3Oct);
        const ImVec2 pill = pitchZoomFitPillCenter(1280.0f);
        renderFrame(stage, host, pill, false, kDt);
        renderFrame(stage, host, pill, true, kDt);
        renderFrame(stage, host, pill, false, kDt);
        check(stage.pitchZoomMode() == pldpf::DpfVizStage::PitchZoomFit,
              "V6c Klick auf Fit schaltet Auto-Fit wieder ein");
        check(stage.testPitchFitInitialized(),
              "V6c Fit uebernimmt die aktuelle Ansicht (kein Sprung)");
    }
}

} // namespace

int main()
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    io.DeltaTime = kDt;
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;

    ImFont* const font = io.Fonts->AddFontDefault();
    io.FontDefault = font;
    unsigned char* pixels = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    pldpf::applyStyle();

    std::printf("WP-89 DPF visualization tests (headless ImGui, no GL/X11)\n");

    testV1SplitDrag();
    testV2ActiveVoiceFade();
    testV3VocoderCepstrum();
    testV3bVocoderHighPitchCepstrum();
    testV4PitchBounds();
    testV5FormantDepthShiftAndCorridor();
    testV7VoiceCharacterTiltFlat();
    testV8VoiceCharacterTiltVocoder();
    testV9FreezePianoRoll();
    testV10OfflineBouncePause();
    testV6aPitchFitTarget();
    testV6bPitchFitDamping();
    testV6cPitchRollZoomHeadless();

    ImGui::DestroyContext();

    if (g_failures != 0)
    {
        std::printf("%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("Alle WP-89 Viz-Checks erfolgreich\n");
    return 0;
}
