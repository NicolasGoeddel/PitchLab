/*
 * PitchLab screenshot generator (tools/screenshots/capture.cpp).
 *
 * Drives the real PitchLabDpfPlugin + PitchLabDpfUI (OpenGL3 / Dear ImGui)
 * with real WAV audio blocks (or a built-in synthetic vocal-formant fallback
 * when datasets/ is absent) and captures pixel-perfect 1140x800 RGB frames via
 * glReadPixels inside a wrapped glXSwapBuffers.
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>

#include "DistrhoPluginInternal.hpp"
#include "DistrhoUIInternal.hpp"
#include "PitchLabDpfPlugin.hpp"
#include "pl_freeze.h"
#include "pl_params.h"

START_NAMESPACE_DISTRHO

// ---------------------------------------------------------------------------
// Global capture hook (intercepts glXSwapBuffers via -Wl,--wrap)
// ---------------------------------------------------------------------------
static std::atomic<bool> gWantCapture{false};
static std::atomic<bool> gCaptured{false};
static std::string gCapturePath;
static int gCapW = 1140;
static int gCapH = 800;

static bool writePpm(const std::string& path, int w, int h,
                     const std::vector<unsigned char>& rgbBottomUp)
{
    std::FILE* fp = std::fopen(path.c_str(), "wb");
    if (fp == nullptr)
        return false;
    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
    const size_t rowBytes = static_cast<size_t>(w) * 3u;
    for (int y = h - 1; y >= 0; --y)
        std::fwrite(rgbBottomUp.data() + static_cast<size_t>(y) * rowBytes,
                    1, rowBytes, fp);
    std::fclose(fp);
    return true;
}

extern "C" void __real_glXSwapBuffers(Display* dpy, GLXDrawable drawable);

extern "C" void __wrap_glXSwapBuffers(Display* dpy, GLXDrawable drawable)
{
    if (gWantCapture.load(std::memory_order_relaxed))
    {
        GLint vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_VIEWPORT, vp);
        const int w = (vp[2] > 0) ? vp[2] : gCapW;
        const int h = (vp[3] > 0) ? vp[3] : gCapH;
        glFinish();
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        std::vector<unsigned char> buf(static_cast<size_t>(w) * h * 3u);
        glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, buf.data());
        const bool ok = writePpm(gCapturePath, w, h, buf);
        std::printf("[capture] %s (%dx%d) %s\n",
                    gCapturePath.c_str(), w, h, ok ? "OK" : "FAIL");
        std::fflush(stdout);
        gWantCapture.store(false, std::memory_order_relaxed);
        gCaptured.store(true, std::memory_order_relaxed);
    }
    __real_glXSwapBuffers(dpy, drawable);
}

// ---------------------------------------------------------------------------
// Minimal WAV reader (PCM 16/24/32 and IEEE float 32) + synthetic fallback
// ---------------------------------------------------------------------------
struct WavData
{
    int sampleRate = 48000;
    std::vector<float> mono;
};

static uint16_t readU16(const unsigned char* p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static uint32_t readU32(const unsigned char* p)
{
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

static bool loadWav(const std::string& path, WavData& out)
{
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs)
        return false;
    const auto sz = ifs.tellg();
    if (sz < 44)
        return false;
    std::vector<unsigned char> data(static_cast<size_t>(sz));
    ifs.seekg(0);
    ifs.read(reinterpret_cast<char*>(data.data()), sz);

    if (std::memcmp(data.data(), "RIFF", 4) != 0
        || std::memcmp(data.data() + 8, "WAVE", 4) != 0)
        return false;

    uint16_t audioFmt = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 48000;
    uint16_t bitsPerSample = 0;
    size_t dataOff = 0;
    uint32_t dataSize = 0;

    size_t off = 12;
    while (off + 8 <= data.size())
    {
        const uint32_t chunkSize = readU32(data.data() + off + 4);
        if (off + 8 + chunkSize > data.size())
            break;
        if (std::memcmp(data.data() + off, "fmt ", 4) == 0 && chunkSize >= 16)
        {
            audioFmt = readU16(data.data() + off + 8);
            channels = readU16(data.data() + off + 10);
            sampleRate = readU32(data.data() + off + 12);
            bitsPerSample = readU16(data.data() + off + 22);
            if (audioFmt == 0xFFFE && chunkSize >= 40)
                audioFmt = readU16(data.data() + off + 32);
        }
        else if (std::memcmp(data.data() + off, "data", 4) == 0)
        {
            dataOff = off + 8;
            dataSize = chunkSize;
        }
        off += 8 + chunkSize + (chunkSize & 1u);
    }

    if (channels == 0 || dataSize == 0 || dataOff == 0)
        return false;

    const size_t bytesPerSample = bitsPerSample / 8u;
    const size_t frameStride = bytesPerSample * channels;
    const size_t numFrames = dataSize / frameStride;
    out.sampleRate = static_cast<int>(sampleRate);
    out.mono.assign(numFrames, 0.0f);

    for (size_t i = 0; i < numFrames; ++i)
    {
        float sum = 0.0f;
        for (uint16_t ch = 0; ch < channels; ++ch)
        {
            const unsigned char* p = data.data() + dataOff + i * frameStride + ch * bytesPerSample;
            float s = 0.0f;
            if (audioFmt == 3 && bitsPerSample == 32)
            {
                std::memcpy(&s, p, 4);
            }
            else if (audioFmt == 1 && bitsPerSample == 16)
            {
                const int16_t v = static_cast<int16_t>(readU16(p));
                s = static_cast<float>(v) / 32768.0f;
            }
            else if (audioFmt == 1 && bitsPerSample == 24)
            {
                int32_t v = (static_cast<int32_t>(p[0]))
                          | (static_cast<int32_t>(p[1]) << 8)
                          | (static_cast<int32_t>(p[2]) << 16);
                if (v & 0x800000) v |= ~0xFFFFFF;
                s = static_cast<float>(v) / 8388608.0f;
            }
            else if (audioFmt == 1 && bitsPerSample == 32)
            {
                int32_t v = static_cast<int32_t>(readU32(p));
                s = static_cast<float>(v) / 2147483648.0f;
            }
            sum += s;
        }
        out.mono[i] = sum / static_cast<float>(channels);
    }
    return true;
}

// Simple resonant bandpass biquad for synthetic vocal formant shaping.
struct FormantBiquad
{
    double b0 = 0.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    void configure(double sr, double freqHz, double q)
    {
        const double w0 = 2.0 * 3.14159265358979323846 * freqHz / sr;
        const double cosW = std::cos(w0);
        const double sinW = std::sin(w0);
        const double alpha = sinW / (2.0 * q);
        const double a0 = 1.0 + alpha;
        b0 = alpha / a0;
        b1 = 0.0;
        b2 = -alpha / a0;
        a1 = (-2.0 * cosW) / a0;
        a2 = (1.0 - alpha) / a0;
    }

    double process(double x)
    {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

// Generates a realistic melodic vocal-formant phrase (used when datasets/ is absent).
static WavData synthVocalPhrase(int sr = 48000, double durationSec = 10.0)
{
    static const double kNotesHz[] = {
        196.00, 261.63, 329.63, 293.66, 261.63, 392.00, 349.23, 329.63,
        293.66, 261.63, 246.94, 261.63
    };
    static const double kFormants[4][3] = {
        { 730.0, 1090.0, 2440.0 }, // /a/
        { 530.0, 1840.0, 2480.0 }, // /e/
        { 270.0, 2290.0, 3010.0 }, // /i/
        { 570.0,  840.0, 2410.0 }, // /o/
    };
    const int kNumNotes = static_cast<int>(sizeof(kNotesHz) / sizeof(kNotesHz[0]));
    const double noteDur = durationSec / static_cast<double>(kNumNotes);

    WavData out;
    out.sampleRate = sr;
    const size_t n = static_cast<size_t>(std::max(1.0, durationSec * sr));
    out.mono.assign(n, 0.0f);

    FormantBiquad f1, f2, f3;
    double phase = 0.0;
    double curHz = kNotesHz[0];
    uint32_t rng = 0x12345678u;

    for (size_t i = 0; i < n; ++i)
    {
        const double t = static_cast<double>(i) / static_cast<double>(sr);
        const int noteIdx = std::min(kNumNotes - 1, static_cast<int>(t / noteDur));
        const double localT = t - noteIdx * noteDur;
        const double targetHz = kNotesHz[noteIdx];

        // Smooth portamento glide between notes.
        curHz += (targetHz - curHz) * (1.0 / (0.045 * sr));
        // Natural ~5.2 Hz vibrato ramping in after onset.
        const double vibAmt = std::min(1.0, localT / 0.18) * 0.011;
        const double f0 = curHz * (1.0 + vibAmt * std::sin(2.0 * 3.14159265358979323846 * 5.2 * t));

        if ((i % 256) == 0)
        {
            const int v = noteIdx % 4;
            f1.configure(sr, kFormants[v][0], 7.0);
            f2.configure(sr, kFormants[v][1], 9.0);
            f3.configure(sr, kFormants[v][2], 12.0);
        }

        // Glottal-like bandlimited pulse excitation (additive saw with gentle tilt).
        phase += f0 / static_cast<double>(sr);
        if (phase >= 1.0)
            phase -= 1.0;
        const int maxH = std::min(28, static_cast<int>((0.42 * sr) / std::max(40.0, f0)));
        double src = 0.0;
        const double twoPiP = 2.0 * 3.14159265358979323846 * phase;
        for (int h = 1; h <= maxH; ++h)
            src += std::sin(twoPiP * h) / std::pow(static_cast<double>(h), 1.12);

        // Simple deterministic noise for breath + subtle consonant onset bursts.
        rng = rng * 1664525u + 1013904223u;
        const double noise = (static_cast<double>(rng & 0xFFFFu) / 32768.0) - 1.0;
        const double burstEnv = (localT < 0.025) ? std::exp(-localT / 0.008) * 0.35 : 0.0;

        // Note amplitude envelope with brief articulation dip between notes.
        const double attack = std::min(1.0, localT / 0.035);
        const double release = std::min(1.0, (noteDur - localT) / 0.045);
        const double amp = 0.24 * attack * release;

        const double vocal = 0.55 * f1.process(src) + 0.35 * f2.process(src) + 0.20 * f3.process(src);
        const double sample = amp * (vocal + 0.06 * noise) + burstEnv * noise * 0.45;
        out.mono[i] = static_cast<float>(std::max(-0.95, std::min(0.95, sample)));
    }
    return out;
}

// Generates a steady sustained /a/ vowel (fallback for Freeze capture).
static WavData synthSustainedVowel(int sr = 48000, double durationSec = 4.0)
{
    WavData out;
    out.sampleRate = sr;
    const size_t n = static_cast<size_t>(durationSec * sr);
    out.mono.assign(n, 0.0f);

    FormantBiquad f1, f2, f3;
    f1.configure(sr, 730.0, 7.5);
    f2.configure(sr, 1090.0, 9.5);
    f3.configure(sr, 2440.0, 12.0);

    double phase = 0.0;
    const double baseHz = 220.0;
    for (size_t i = 0; i < n; ++i)
    {
        const double t = static_cast<double>(i) / static_cast<double>(sr);
        const double f0 = baseHz * (1.0 + 0.006 * std::sin(2.0 * 3.14159265358979323846 * 4.8 * t));
        phase += f0 / static_cast<double>(sr);
        if (phase >= 1.0)
            phase -= 1.0;
        double src = 0.0;
        const double twoPiP = 2.0 * 3.14159265358979323846 * phase;
        for (int h = 1; h <= 24; ++h)
            src += std::sin(twoPiP * h) / std::pow(static_cast<double>(h), 1.1);
        const double vocal = 0.55 * f1.process(src) + 0.35 * f2.process(src) + 0.20 * f3.process(src);
        out.mono[i] = static_cast<float>(std::max(-0.9, std::min(0.9, 0.24 * vocal)));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Host shim callbacks for PluginExporter / UIExporter
// ---------------------------------------------------------------------------
static PitchLabDpfPlugin* gPluginPtr = nullptr;

static void uiEditParamCb(void*, uint32_t, bool) {}
static void uiSetParamCb(void*, uint32_t index, float value)
{
    if (gPluginPtr != nullptr)
        gPluginPtr->testSetParameter(index, value);
}
static void uiSetStateCb(void*, const char* key, const char* value)
{
    if (gPluginPtr != nullptr && key != nullptr && value != nullptr)
        gPluginPtr->testSetState(key, value);
}
static void uiSendNoteCb(void*, uint8_t, uint8_t, uint8_t) {}
static void uiSetSizeCb(void*, uint, uint) {}
static bool uiFileReqCb(void*, const char*) { return false; }

// ---------------------------------------------------------------------------
// Harness helper
// ---------------------------------------------------------------------------
struct Harness
{
    PitchLabDpfPlugin* plugin = nullptr;
    UIExporter* ui = nullptr;
    double sr = 48000.0;
    uint32_t block = 256;
    std::vector<float> inL, inR, outL, outR;

    void setParam(PL_ParamId id, float val)
    {
        const uint32_t idx = static_cast<uint32_t>(id);
        plugin->testSetParameter(idx, val);
        ui->parameterChanged(idx, val);
    }

    void resetDefaults()
    {
        for (int i = 0; i < PL_PARAM_COUNT; ++i)
        {
            const PL_ParamDesc* d = pl_params_at(i);
            if (d != nullptr)
                setParam(static_cast<PL_ParamId>(i), static_cast<float>(d->def));
        }
        plugin->testService();
    }

    void setTabs(int stageTab, int deckTab)
    {
        char b[16];
        std::snprintf(b, sizeof(b), "%d", stageTab);
        plugin->testSetState("uiStageTab", b);
        ui->stateChanged("uiStageTab", b);
        std::snprintf(b, sizeof(b), "%d", deckTab);
        plugin->testSetState("uiDeckTab", b);
        ui->stateChanged("uiDeckTab", b);
        plugin->testSetState("uiDeckCollapsed", "0");
        ui->stateChanged("uiDeckCollapsed", "0");
    }

    void tickUi(int frames = 1, int sleepMs = 18)
    {
        for (int i = 0; i < frames; ++i)
        {
            ui->repaint();
            ui->plugin_idle();
            if (sleepMs > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        }
    }

    void pumpAudio(const WavData& wav, double startSec, double durationSec,
                   const MidiEvent* midi = nullptr, uint32_t midiCount = 0,
                   bool sendMidiOnFirst = false,
                   bool holdFreeze = false, bool releaseFreezeAfter = false,
                   double uiIntervalSec = (1.0 / 60.0), int uiSleepMs = 17)
    {
        inL.assign(block, 0.0f);
        inR.assign(block, 0.0f);
        outL.assign(block, 0.0f);
        outR.assign(block, 0.0f);

        const size_t startFrame = static_cast<size_t>(std::max(0.0, startSec) * sr);
        const size_t totalFrames = static_cast<size_t>(std::max(0.0, durationSec) * sr);
        const size_t numBlocks = (totalFrames + block - 1) / block;
        const double blocksPerUi = (sr * uiIntervalSec) / static_cast<double>(block);
        double uiAccum = 0.0;

        if (holdFreeze)
            plugin->uiSetFreezeHold(true);

        for (size_t b = 0; b < numBlocks; ++b)
        {
            for (uint32_t i = 0; i < block; ++i)
            {
                const size_t idx = (startFrame + b * block + i) % wav.mono.size();
                inL[i] = wav.mono[idx];
                inR[i] = 0.0f;
            }
            const float* ins[2] = { inL.data(), inR.data() };
            float* outs[2] = { outL.data(), outR.data() };
            MidiEvent mOut[16];
            uint32_t mOutCount = 0;

            const bool withMidi = sendMidiOnFirst && (b == 2) && (midi != nullptr);
            plugin->testRun(ins, outs, block,
                            withMidi ? midi : nullptr,
                            withMidi ? midiCount : 0u,
                            mOut, 16u, &mOutCount);

            if ((b % 4) == 0)
                plugin->testService();

            uiAccum += 1.0;
            if (uiAccum >= blocksPerUi)
            {
                uiAccum -= blocksPerUi;
                ui->repaint();
                ui->plugin_idle();
                if (uiSleepMs > 0)
                    std::this_thread::sleep_for(std::chrono::milliseconds(uiSleepMs));
            }
        }

        if (releaseFreezeAfter)
            plugin->uiSetFreezeHold(false);
    }

    void capture(const std::string& ppmPath)
    {
        tickUi(3, 20);
        gCapturePath = ppmPath;
        gCaptured.store(false, std::memory_order_relaxed);
        gWantCapture.store(true, std::memory_order_relaxed);
        for (int tries = 0; tries < 20 && !gCaptured.load(std::memory_order_relaxed); ++tries)
        {
            ui->repaint();
            ui->plugin_idle();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!gCaptured.load(std::memory_order_relaxed))
            std::fprintf(stderr, "[capture] TIMEOUT waiting for %s\n", ppmPath.c_str());
    }
};

static MidiEvent makeNoteOn(uint8_t note, uint8_t vel, uint32_t frame = 0)
{
    MidiEvent ev{};
    ev.frame = frame;
    ev.size = 3;
    ev.data[0] = 0x90;
    ev.data[1] = note;
    ev.data[2] = vel;
    return ev;
}

static MidiEvent makeCC(uint8_t cc, uint8_t val, uint32_t frame = 0)
{
    MidiEvent ev{};
    ev.frame = frame;
    ev.size = 3;
    ev.data[0] = 0xB0;
    ev.data[1] = cc;
    ev.data[2] = val;
    return ev;
}

static MidiEvent makeChannelAftertouch(uint8_t val, uint32_t frame = 0)
{
    MidiEvent ev{};
    ev.frame = frame;
    ev.size = 2;
    ev.data[0] = 0xD0;
    ev.data[1] = val;
    return ev;
}

static MidiEvent makePitchBend(uint16_t val14, uint32_t frame = 0)
{
    MidiEvent ev{};
    ev.frame = frame;
    ev.size = 3;
    ev.data[0] = 0xE0;
    ev.data[1] = static_cast<uint8_t>(val14 & 0x7Fu);
    ev.data[2] = static_cast<uint8_t>((val14 >> 7) & 0x7Fu);
    return ev;
}

static MidiEvent makeAllNotesOff()
{
    return makeCC(123, 0, 0);
}

END_NAMESPACE_DISTRHO

int main(int argc, char** argv)
{
    using namespace DISTRHO;

    const std::string outDir = (argc > 1) ? argv[1] : "tmp/screenshots_build/raw";
    const std::string repoRoot = (argc > 2) ? argv[2] : ".";

    WavData vocalLine, vowelA;
    const std::string vocalPath = repoRoot + "/datasets/Nicolas Amazing Grace.wav";
    const std::string vowelPath = repoRoot + "/datasets/Nicolas Vowel A (D2 to A4).wav";

    if (loadWav(vocalPath, vocalLine))
    {
        std::printf("Loaded vocal WAV: %s (%d Hz, %.2f s)\n",
                    vocalPath.c_str(), vocalLine.sampleRate,
                    static_cast<double>(vocalLine.mono.size()) / vocalLine.sampleRate);
    }
    else
    {
        std::printf("Dataset WAV not found (%s); using synthetic vocal-formant phrase.\n",
                    vocalPath.c_str());
        vocalLine = synthVocalPhrase(48000, 12.0);
    }

    if (loadWav(vowelPath, vowelA))
    {
        std::printf("Loaded vowel WAV: %s (%d Hz, %.2f s)\n",
                    vowelPath.c_str(), vowelA.sampleRate,
                    static_cast<double>(vowelA.mono.size()) / vowelA.sampleRate);
    }
    else
    {
        std::printf("Dataset WAV not found (%s); using synthetic sustained vowel.\n",
                    vowelPath.c_str());
        vowelA = synthSustainedVowel(vocalLine.sampleRate, 6.0);
    }

    d_nextSampleRate = vocalLine.sampleRate;
    d_nextBufferSize = 256;
    d_nextPluginIsDummy = false;
    d_nextPluginIsSelfTest = true;

    PitchLabDpfPlugin plugin;
    gPluginPtr = &plugin;
    plugin.testPrepare(vocalLine.sampleRate, 256);
    plugin.testActivate();
    plugin.testService();

    // Set initial saved UI geometry before creating UIExporter.
    plugin.testSetState("uiWidth", "1140");
    plugin.testSetState("uiHeight", "800");
    plugin.testSetState("uiStageTab", "0");
    plugin.testSetState("uiDeckTab", "4");
    plugin.testSetState("uiDeckCollapsed", "0");

    UIExporter ui(nullptr, 0, vocalLine.sampleRate,
                  uiEditParamCb, uiSetParamCb, uiSetStateCb,
                  uiSendNoteCb, uiSetSizeCb, uiFileReqCb,
                  nullptr, &plugin, 1.0,
                  DGL_NAMESPACE::Application::kTypeAuto,
                  0, 0xffffffff, "PitchLabShot");
    ui.setWindowVisible(true);

    Harness h;
    h.plugin = &plugin;
    h.ui = &ui;
    h.sr = vocalLine.sampleRate;
    h.block = 256;

    // Warm up GL / fonts for a few frames.
    h.tickUi(6, 20);

    // -----------------------------------------------------------------------
    // 1. overview.ppm (Pitch & Piano stage + Voices & Mix deck)
    //    Source for: overview.png, viz_pitch_piano.png,
    //                section_quick_bar.png, section_voices_mix.png
    // -----------------------------------------------------------------------
    h.resetDefaults();
    h.setParam(PL_PARAM_PITCH_SOURCE, 4.0f);       // Scale
    h.setParam(PL_PARAM_HARMONY_KEY, 0.0f);        // C
    h.setParam(PL_PARAM_HARMONY_SCALE, 0.0f);      // Major
    h.setParam(PL_PARAM_HARMONY_VOICING, 10.0f);   // SATB Choir
    h.setParam(PL_PARAM_ENGINE_MOTOR, 3.0f);       // WSOLA (Cepstrum LPC active)
    h.setParam(PL_PARAM_FORMANT_MODE, 1.0f);       // Preserve
    h.setParam(PL_PARAM_FORMANT_MODEL, 4.0f);      // Cepstrum LPC
    h.setParam(PL_PARAM_FORMANT_SHIFT, 100.0f);
    h.setParam(PL_PARAM_FORMANT_MIX, 100.0f);
    h.setParam(PL_PARAM_MAX_VOICES, 6.0f);
    h.setParam(PL_PARAM_VOICE_MIX, 2.0f);          // Auto AGC
    h.setParam(PL_PARAM_DRY_WET, 75.0f);
    h.setParam(PL_PARAM_SPREAD, 60.0f);
    h.setParam(PL_PARAM_CHOIR_BASS_DB, 1.5f);
    h.setParam(PL_PARAM_CHOIR_AIR_DB, 2.0f);
    h.setParam(PL_PARAM_HUMANIZE_AMOUNT, 35.0f);
    h.setParam(PL_PARAM_HUMANIZE_TIMING_MS, 14.0f);
    h.setParam(PL_PARAM_HUMANIZE_DETUNE_CENTS, 10.0f);
    h.setParam(PL_PARAM_HUMANIZE_FORMANT_SPREAD, 25.0f);
    h.setParam(PL_PARAM_WET_ATTACK_SWELL_MS, 25.0f);
    h.setParam(PL_PARAM_BEATBOX_BYPASS, 0.0f);
    h.setParam(PL_PARAM_DETECTOR_SYNC_MODE, 1.0f); // Auto
    plugin.testService();

    h.setTabs(0, 4); // Pitch & Piano + Voices & Mix
    h.pumpAudio(vocalLine, 0.0, 6.6);
    PL_UiState uiSt{};
    plugin.telemetry().getUi(uiSt);
    std::printf("[state] overview: voiced=%d f0=%.1f Hz note=%d activeVoices=%d peakOutL=%.3f\n",
                uiSt.voiced, uiSt.f0, uiSt.note, uiSt.activeVoices,
                plugin.telemetry().getPeakOutL());
    h.capture(outDir + "/overview.ppm");

    // -----------------------------------------------------------------------
    // 2. harmony.ppm (Spectrum & Formant stage + Harmony deck)
    //    Source for: harmony.png, viz_spectrum.png, section_harmony_scale.png
    // -----------------------------------------------------------------------
    h.setParam(PL_PARAM_ENGINE_MOTOR, 4.0f);       // Multi-Res FFT
    h.setParam(PL_PARAM_FFT_SIZE, 2.0f);           // 4096
    h.setParam(PL_PARAM_MULTIRES_SPLIT_HZ, 1400.0f);
    h.setParam(PL_PARAM_FORMANT_MODE, 1.0f);       // Preserve
    h.setParam(PL_PARAM_FORMANT_MODEL, 4.0f);      // Cepstrum LPC
    h.setParam(PL_PARAM_HUMANIZE_AMOUNT, 45.0f);
    h.setParam(PL_PARAM_HUMANIZE_FORMANT_SPREAD, 40.0f);
    h.setParam(PL_PARAM_HARMONY_MOTION, 35.0f);
    h.setParam(PL_PARAM_HARMONY_AVOID_LEAD, 1.0f);
    h.setParam(PL_PARAM_HARMONY_VOICING, 10.0f);   // SATB Choir
    plugin.testService();

    h.setTabs(1, 2); // Spectrum & Formant + Harmony
    h.pumpAudio(vocalLine, 2.0, 2.2);
    plugin.telemetry().getUi(uiSt);
    std::printf("[state] harmony: voiced=%d f0=%.1f Hz note=%d activeVoices=%d\n",
                uiSt.voiced, uiSt.f0, uiSt.note, uiSt.activeVoices);
    h.capture(outDir + "/harmony.ppm");

    // -----------------------------------------------------------------------
    // 3. Engine deck variants (uiDeckTab = 0)
    // -----------------------------------------------------------------------
    h.setTabs(1, 0);

    // 3a. Multi-Res FFT (motor = 4)
    h.setParam(PL_PARAM_ENGINE_MOTOR, 4.0f);
    h.setParam(PL_PARAM_FFT_SIZE, 2.0f);           // 4096
    h.setParam(PL_PARAM_OVERSAMPLING, 0.0f);       // 4x
    h.setParam(PL_PARAM_MULTIRES_SHORT_FFT, 0.0f); // Auto
    h.setParam(PL_PARAM_MULTIRES_SPLIT_HZ, 1400.0f);
    plugin.testService();
    h.pumpAudio(vocalLine, 4.0, 0.6);
    h.capture(outDir + "/deck_engine_multires.ppm");

    // 3b. Phase Vocoder (motor = 0)
    h.setParam(PL_PARAM_ENGINE_MOTOR, 0.0f);
    h.setParam(PL_PARAM_FFT_SIZE, 2.0f);           // 4096
    h.setParam(PL_PARAM_OVERSAMPLING, 0.0f);       // 4x
    plugin.testService();
    h.pumpAudio(vocalLine, 4.0, 0.4);
    h.capture(outDir + "/deck_engine_vocoder.ppm");

    // 3c. Pitch-Sync FFT (motor = 2)
    h.setParam(PL_PARAM_ENGINE_MOTOR, 2.0f);
    h.setParam(PL_PARAM_PSYNC_WINDOW_MS, 40.0f);
    plugin.testService();
    h.pumpAudio(vocalLine, 4.0, 0.4);
    h.capture(outDir + "/deck_engine_psync.ppm");

    // 3d. WSOLA / PSOLA time-domain (motor = 3)
    h.setParam(PL_PARAM_ENGINE_MOTOR, 3.0f);
    plugin.testService();
    h.pumpAudio(vocalLine, 4.0, 0.4);
    h.capture(outDir + "/deck_engine_time_domain.ppm");

    // Restore Multi-Res FFT for subsequent shots.
    h.setParam(PL_PARAM_ENGINE_MOTOR, 4.0f);
    plugin.testService();

    // -----------------------------------------------------------------------
    // 4. Harmony deck variants (uiDeckTab = 2)
    // -----------------------------------------------------------------------
    h.setTabs(1, 2);

    // Custom Choir
    h.setParam(PL_PARAM_PITCH_SOURCE, 4.0f);       // Scale
    h.setParam(PL_PARAM_HARMONY_KEY, 0.0f);        // C
    h.setParam(PL_PARAM_HARMONY_SCALE, 0.0f);      // Major
    h.setParam(PL_PARAM_HARMONY_VOICING, 15.0f);   // Custom Choir
    h.setParam(PL_PARAM_MAX_VOICES, 8.0f);
    h.setParam(PL_PARAM_HARMONY_SLOT_1, 1.0f);     // Bass
    h.setParam(PL_PARAM_HARMONY_SLOT_2, 2.0f);     // Baritone
    h.setParam(PL_PARAM_HARMONY_SLOT_3, 3.0f);     // Tenor
    h.setParam(PL_PARAM_HARMONY_SLOT_4, 4.0f);     // Alto
    h.setParam(PL_PARAM_HARMONY_SLOT_5, 4.0f);     // Alto (2x)
    h.setParam(PL_PARAM_HARMONY_SLOT_6, 5.0f);     // Soprano
    h.setParam(PL_PARAM_HARMONY_SLOT_7, 7.0f);     // Follow +3rd
    h.setParam(PL_PARAM_HARMONY_SLOT_8, 8.0f);     // Follow +5th
    for (int s = 8; s < 16; ++s)
        h.setParam(pl_params_harmony_slot_id(s), 0.0f);
    h.setParam(PL_PARAM_HARMONY_MOTION, 35.0f);
    h.setParam(PL_PARAM_HARMONY_AVOID_LEAD, 1.0f);
    plugin.testService();
    h.pumpAudio(vocalLine, 2.0, 0.5);
    h.capture(outDir + "/deck_harmony_custom_choir.ppm");

    // MIDI Chord
    h.setParam(PL_PARAM_PITCH_SOURCE, 5.0f);       // MIDI Chord
    h.setParam(PL_PARAM_HARMONY_VOICING, 10.0f);   // SATB Choir
    h.setParam(PL_PARAM_HARMONY_CHORD_HOLD, 1.0f); // On
    h.setParam(PL_PARAM_MAX_VOICES, 6.0f);
    plugin.testService();
    MidiEvent cmaj7[4] = {
        makeNoteOn(48, 100), // C3
        makeNoteOn(52, 96),  // E3
        makeNoteOn(55, 92),  // G3
        makeNoteOn(59, 90)   // B3
    };
    h.pumpAudio(vocalLine, 2.0, 0.6, cmaj7, 4, true);
    h.capture(outDir + "/deck_harmony_midi_chord.ppm");

    MidiEvent clearChord[1] = { makeAllNotesOff() };
    h.pumpAudio(vocalLine, 2.6, 0.1, clearChord, 1, true);

    // Fixed Stack
    h.setParam(PL_PARAM_PITCH_SOURCE, 6.0f);       // Fixed Stack
    h.setParam(PL_PARAM_MAX_VOICES, 6.0f);
    h.setParam(PL_PARAM_STACK_FILL, 0.0f);
    h.setParam(PL_PARAM_STACK_SLOT_1, -12.0f);
    h.setParam(PL_PARAM_STACK_SLOT_2, 0.0f);
    h.setParam(PL_PARAM_STACK_SLOT_3, 7.0f);
    h.setParam(PL_PARAM_STACK_SLOT_4, 12.0f);
    h.setParam(PL_PARAM_STACK_SLOT_5, 19.0f);
    h.setParam(PL_PARAM_STACK_SLOT_6, -25.0f);
    h.setParam(PL_PARAM_STACK_SLOT_7, -25.0f);
    h.setParam(PL_PARAM_STACK_SLOT_8, -25.0f);
    plugin.testService();
    h.pumpAudio(vocalLine, 2.8, 0.5);
    h.capture(outDir + "/deck_harmony_fixed_stack.ppm");

    // Restore Scale mode for subsequent shots.
    h.setParam(PL_PARAM_PITCH_SOURCE, 4.0f);
    h.setParam(PL_PARAM_HARMONY_VOICING, 10.0f);
    h.setParam(PL_PARAM_MAX_VOICES, 6.0f);
    plugin.testService();

    // -----------------------------------------------------------------------
    // 5. Formant & Beatbox deck (uiDeckTab = 1)
    //    Source for: section_formant_beatbox.png, section_header.png,
    //                section_signal_chain.png (all 7 cards active + LEDs/ON)
    // -----------------------------------------------------------------------
    h.setParam(PL_PARAM_BEATBOX_BYPASS, 1.0f);     // DSP
    h.setParam(PL_PARAM_FORMANT_MODE, 1.0f);       // Preserve
    h.setParam(PL_PARAM_FORMANT_MODEL, 4.0f);      // Cepstrum LPC
    h.setParam(PL_PARAM_FORMANT_LOOKAHEAD, 1.0f);  // On
    h.setParam(PL_PARAM_LPC_ORDER, 64.0f);
    plugin.testService();
    h.setTabs(1, 1);
    h.pumpAudio(vocalLine, 2.0, 1.2);
    plugin.telemetry().getUi(uiSt);
    std::printf("[state] header/chain: voiced=%d f0=%.1f Hz note=%d activeVoices=%d peakOut=%.3f\n",
                uiSt.voiced, uiSt.f0, uiSt.note, uiSt.activeVoices,
                plugin.telemetry().getPeakOut());
    h.capture(outDir + "/deck_formant_beatbox.ppm");

    // -----------------------------------------------------------------------
    // 6. Humanize deck (uiDeckTab = 3)
    // -----------------------------------------------------------------------
    h.setParam(PL_PARAM_BEATBOX_BYPASS, 0.0f);
    h.setParam(PL_PARAM_HUMANIZE_AMOUNT, 65.0f);
    h.setParam(PL_PARAM_HUMANIZE_TIMING_MS, 18.0f);
    h.setParam(PL_PARAM_HUMANIZE_DETUNE_CENTS, 12.0f);
    h.setParam(PL_PARAM_HUMANIZE_SCOOP, 35.0f);
    h.setParam(PL_PARAM_HUMANIZE_DYNAMICS, 30.0f);
    h.setParam(PL_PARAM_HUMANIZE_FORMANT_SPREAD, 40.0f);
    h.setParam(PL_PARAM_VOICE_CHARACTER, 25.0f);
    h.setParam(PL_PARAM_HUMANIZE_RETRIGGER_MS, 80.0f);
    plugin.testService();
    h.setTabs(1, 3);
    h.pumpAudio(vocalLine, 2.2, 1.2);
    h.capture(outDir + "/deck_humanize.ppm");

    // -----------------------------------------------------------------------
    // 7. MIDI & Expr deck (uiDeckTab = 5)
    // -----------------------------------------------------------------------
    h.setParam(PL_PARAM_PITCH_SOURCE, 3.0f);       // MIDI Poly
    h.setParam(PL_PARAM_PITCH_REFERENCE, 0.0f);    // Target Note
    h.setParam(PL_PARAM_MIDI_OUT_ENABLED, 1.0f);
    h.setParam(PL_PARAM_BEND_RANGE, 12.0f);
    h.setParam(PL_PARAM_PITCH_WHEEL_RANGE, 2.0f);
    h.setParam(PL_PARAM_VELOCITY_DEPTH, 60.0f);
    h.setParam(PL_PARAM_MOD_DEPTH_CENTS, 50.0f);
    h.setParam(PL_PARAM_AFTERTOUCH_MODE, 2.0f);    // Vibrato
    h.setParam(PL_PARAM_VOICE_UNISON, 1.0f);       // 2x
    h.setParam(PL_PARAM_FREEZE_MIDI_CC, 64.0f);
    plugin.testService();
    h.setTabs(0, 5);
    MidiEvent chord[3] = {
        makeNoteOn(60, 100),
        makeNoteOn(64, 96),
        makeNoteOn(67, 92)
    };
    h.pumpAudio(vocalLine, 2.5, 1.1, chord, 3, true);
    h.capture(outDir + "/deck_midi_expr.ppm");

    MidiEvent allOff[1] = { makeAllNotesOff() };
    h.pumpAudio(vocalLine, 3.6, 0.1, allOff, 1, true);

    // -----------------------------------------------------------------------
    // 8. Detection deck (uiDeckTab = 6)
    // -----------------------------------------------------------------------
    h.setParam(PL_PARAM_PITCH_SOURCE, 4.0f);       // Scale
    h.setParam(PL_PARAM_PITCH_DETECTOR, 0.0f);     // YIN
    h.setParam(PL_PARAM_DETECTION_PROFILE, 0.0f);  // Vocal
    h.setParam(PL_PARAM_PITCH_MIN_HZ, 55.0f);
    h.setParam(PL_PARAM_PITCH_MAX_HZ, 1100.0f);
    h.setParam(PL_PARAM_LEVEL_GATE_DB, -54.0f);
    h.setParam(PL_PARAM_DETECTOR_SYNC_MODE, 1.0f); // Auto
    plugin.testService();
    h.setTabs(0, 6);
    h.pumpAudio(vocalLine, 2.0, 1.3);
    plugin.telemetry().getUi(uiSt);
    std::printf("[state] detection: voiced=%d f0=%.1f Hz note=%d conf=%.2f\n",
                uiSt.voiced, uiSt.f0, uiSt.note, uiSt.confidence);
    h.capture(outDir + "/deck_detection.ppm");

    // -----------------------------------------------------------------------
    // 9. Freeze & Env deck (uiDeckTab = 7)
    // -----------------------------------------------------------------------
    h.setParam(PL_PARAM_PITCH_SOURCE, 4.0f);       // Scale
    h.setParam(PL_PARAM_FREEZE_MODE, 0.0f);        // Smooth Pad
    h.setParam(PL_PARAM_FREEZE_AUTO_LEVEL, 1.0f);  // On
    h.setParam(PL_PARAM_FREEZE_PITCH_FOLLOW, 0.0f);// Frozen
    h.setParam(PL_PARAM_FREEZE_XFADE_PCT, 25.0f);
    h.setParam(PL_PARAM_ENV_ATTACK_MS, 40.0f);
    h.setParam(PL_PARAM_ENV_DECAY_MS, 250.0f);
    h.setParam(PL_PARAM_ENV_SUSTAIN_PCT, 75.0f);
    h.setParam(PL_PARAM_ENV_RELEASE_MS, 450.0f);
    plugin.testService();
    h.setTabs(0, 7);

    h.pumpAudio(vowelA, 3.0, 0.5);
    h.pumpAudio(vowelA, 4.8, 0.72, nullptr, 0, false, true, true);
    h.pumpAudio(vowelA, 3.2, 0.6);
    plugin.telemetry().getUi(uiSt);
    std::printf("[state] freeze: state=%d loopSec=%.2f f0=%.1f playPos=%.2f\n",
                uiSt.freezeState, uiSt.freezeLoopSec,
                uiSt.freezeCapturedF0, uiSt.freezePlayPos01);
    h.capture(outDir + "/deck_freeze_env.ppm");

    // -----------------------------------------------------------------------
    // 10. viz_waterfall.ppm (Waterfall stage tab = 2, full 256-column sweep)
    //     DpfVizStage::drawWaterfall() appends 1 column per >= 33.3 ms wall
    //     time when new audio arrives (kWfW = 256). Pump ~262 frames at 35 ms.
    // -----------------------------------------------------------------------
    h.setParam(PL_PARAM_PITCH_SOURCE, 4.0f);       // Scale
    h.setParam(PL_PARAM_HARMONY_KEY, 0.0f);        // C
    h.setParam(PL_PARAM_HARMONY_SCALE, 0.0f);      // Major
    h.setParam(PL_PARAM_HARMONY_VOICING, 10.0f);   // SATB Choir
    h.setParam(PL_PARAM_ENGINE_MOTOR, 4.0f);       // Multi-Res FFT
    h.setParam(PL_PARAM_FORMANT_MODE, 1.0f);       // Preserve
    h.setParam(PL_PARAM_FORMANT_MODEL, 4.0f);      // Cepstrum LPC
    h.setParam(PL_PARAM_BEATBOX_BYPASS, 1.0f);     // DSP
    h.setParam(PL_PARAM_DRY_WET, 75.0f);
    h.setParam(PL_PARAM_MAX_VOICES, 6.0f);
    plugin.testService();
    h.setTabs(2, 4); // Waterfall + Voices & Mix
    // ~9.2 s of audio pushed in 262 UI ticks spaced 35 ms apart fills kWfW=256.
    h.pumpAudio(vocalLine, 0.0, 9.2, nullptr, 0, false, false, false, 0.035, 35);
    std::printf("[state] waterfall: filled 256-column spectrogram\n");
    h.capture(outDir + "/stage_waterfall.ppm");

    // -----------------------------------------------------------------------
    // 11. viz_xray.ppm (Engine X-Ray stage tab = 3)
    //     Custom Choir (8 active voices with stereo spread), Beatbox DSP,
    //     Auto AGC, Formant Preserve, MIDI Out + live CC1/Aftertouch/PitchWheel.
    // -----------------------------------------------------------------------
    h.setParam(PL_PARAM_PITCH_SOURCE, 4.0f);       // Scale
    h.setParam(PL_PARAM_HARMONY_KEY, 0.0f);        // C
    h.setParam(PL_PARAM_HARMONY_SCALE, 0.0f);      // Major
    h.setParam(PL_PARAM_HARMONY_VOICING, 15.0f);   // Custom Choir
    h.setParam(PL_PARAM_MAX_VOICES, 8.0f);
    h.setParam(PL_PARAM_HARMONY_SLOT_1, 1.0f);     // Bass
    h.setParam(PL_PARAM_HARMONY_SLOT_2, 2.0f);     // Baritone
    h.setParam(PL_PARAM_HARMONY_SLOT_3, 3.0f);     // Tenor
    h.setParam(PL_PARAM_HARMONY_SLOT_4, 4.0f);     // Alto
    h.setParam(PL_PARAM_HARMONY_SLOT_5, 4.0f);     // Alto
    h.setParam(PL_PARAM_HARMONY_SLOT_6, 5.0f);     // Soprano
    h.setParam(PL_PARAM_HARMONY_SLOT_7, 7.0f);     // Follow +3rd
    h.setParam(PL_PARAM_HARMONY_SLOT_8, 8.0f);     // Follow +5th
    for (int s = 8; s < 16; ++s)
        h.setParam(pl_params_harmony_slot_id(s), 0.0f);
    h.setParam(PL_PARAM_BEATBOX_BYPASS, 1.0f);     // DSP
    h.setParam(PL_PARAM_VOICE_MIX, 2.0f);          // Auto AGC
    h.setParam(PL_PARAM_MIDI_OUT_ENABLED, 1.0f);   // On
    h.setParam(PL_PARAM_FREEZE_MIDI_CC, 127.0f);   // Avoid CC64 colliding with Freeze
    h.setParam(PL_PARAM_ENGINE_MOTOR, 4.0f);       // Multi-Res FFT
    h.setParam(PL_PARAM_FORMANT_MODE, 1.0f);       // Preserve
    h.setParam(PL_PARAM_FORMANT_MODEL, 4.0f);      // Cepstrum LPC
    plugin.testService();
    h.setTabs(3, 0); // Engine X-Ray + Engine deck

    MidiEvent exprEvents[4] = {
        makeCC(1, 84),                // CC1 Mod Wheel ~66%
        makeChannelAftertouch(58),    // Aftertouch ~46%
        makePitchBend(10240),         // Pitch Wheel +0.25
        makeCC(64, 127)               // CC64 Sustain ON
    };
    h.pumpAudio(vocalLine, 2.0, 1.4, exprEvents, 4, true);
    plugin.telemetry().getUi(uiSt);
    std::printf("[state] xray: voiced=%d f0=%.1f activeVoices=%d bbHarm=%.4f bbPerc=%.4f mod=%.2f at=%.2f pb=%.2f sus=%d\n",
                uiSt.voiced, uiSt.f0, uiSt.activeVoices,
                uiSt.bbHarmRms, uiSt.bbPercRms,
                uiSt.modWheelIn, uiSt.aftertouchIn, uiSt.pitchWheelIn, uiSt.sustainIn);
    h.capture(outDir + "/stage_xray.ppm");

    plugin.testDeactivate();
    gPluginPtr = nullptr;
    return 0;
}
