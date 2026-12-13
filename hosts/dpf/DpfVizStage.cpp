/*
 * PitchLab - DPF Lab UI visualization stage implementation.
 */
#include "DpfVizStage.hpp"

#include "DpfTelemetryBridge.hpp"
#include "DpfUiStyle.hpp"
#include "pl_chord_detect.h"
#include "pl_fft.h"
#include "pl_formant.h"
#include "pl_lpc.h"
#include "pl_params.h"

#if !defined(GL_GLEXT_PROTOTYPES)
# define GL_GLEXT_PROTOTYPES
#endif
#include <GL/gl.h>
#include <GL/glext.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace pldpf {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kFMin = 40.0f;
constexpr float kFMax = 16000.0f;
constexpr float kDbMin = -90.0f;
constexpr float kDbMax = 0.0f;

float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

float lerp(float a, float b, float t) { return a + (b - a) * t; }

bool isWhiteKey(int note)
{
    switch (note % 12)
    {
    case 0: case 2: case 4: case 5: case 7: case 9: case 11:
        return true;
    default:
        return false;
    }
}

struct Rect
{
    float x, y, w, h;
};

float noteToY(double midi, Rect r, int lo, int hi)
{
    const double t = (midi - static_cast<double>(lo))
                   / static_cast<double>(std::max(1, hi - lo));
    return r.y + (1.0f - clampf(static_cast<float>(t), 0.0f, 1.0f)) * r.h;
}

float freqToX(float hz, Rect r)
{
    const float t = std::log(clampf(hz, kFMin, kFMax) / kFMin)
                  / std::log(kFMax / kFMin);
    return r.x + t * r.w;
}

float xToFreq(float x, Rect r)
{
    const float t = clampf((x - r.x) / r.w, 0.0f, 1.0f);
    return kFMin * std::pow(kFMax / kFMin, t);
}

float dbToY(float db, Rect r)
{
    const float t = (clampf(db, kDbMin, kDbMax) - kDbMin) / (kDbMax - kDbMin);
    return r.y + r.h * (1.0f - t);
}

ImVec2 rectMin(ImVec2 p, ImVec2 s) { return p; }
ImVec2 rectMax(ImVec2 p, ImVec2 s) { return ImVec2(p.x + s.x, p.y + s.y); }

void drawMeterRow(ImDrawList* dl, ImVec2 pos, float width, const char* label,
                  const char* value, float v01, ImU32 color)
{
    const Theme& t = theme();
    text(dl, pos, t.textSecond, label, 10.5f, uiFont());
    const float tw = textWidth(value, 10.5f, monoFont());
    text(dl, ImVec2(pos.x + width - tw, pos.y), color, value, 10.5f, monoFont());
    const ImVec2 bmin(pos.x, pos.y + 14.0f);
    const ImVec2 bmax(pos.x + width, pos.y + 20.0f);
    meter(dl, bmin, bmax, v01, color, t.bgInput, false);
}

double stageNow()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

/* Uses the log-frequency lookup tables built in rebuildTables(): bin0/bin1
 * are clamped bin indices, frac is the interpolation weight. */
void drawSpectrumCurve(ImDrawList* dl, const float* db,
                       const float* bin0, const float* bin1,
                       const float* frac, Rect r, ImU32 color,
                       float thickness, bool fill)
{
    const int steps = 280;
    ImVec2 pts[281];
    for (int i = 0; i <= steps; ++i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        const int b0 = static_cast<int>(bin0[i]);
        const int b1 = static_cast<int>(bin1[i]);
        const float dbv = db[b0] + (db[b1] - db[b0]) * frac[i];
        pts[i] = ImVec2(r.x + t * r.w, dbToY(dbv, r));
    }
    if (fill)
    {
        for (int i = 0; i < steps; ++i)
        {
            const ImU32 c = ac(color, 0.10f);
            dl->AddLine(ImVec2(pts[i].x, pts[i].y),
                        ImVec2(pts[i].x, r.y + r.h), c, 1.0f);
        }
    }
    dl->AddPolyline(pts, steps + 1, color, 0, thickness);
}

/* WP-101: translucent Multi-Voice Formant Corridor (lower/upper edge). */
void drawSpectrumBand(ImDrawList* dl, const float* loDb, const float* hiDb,
                      const float* bin0, const float* bin1,
                      const float* frac, Rect r, ImU32 color)
{
    const int steps = 280;
    ImVec2 lo[281];
    ImVec2 hi[281];
    for (int i = 0; i <= steps; ++i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        const int b0 = static_cast<int>(bin0[i]);
        const int b1 = static_cast<int>(bin1[i]);
        const float loV = loDb[b0] + (loDb[b1] - loDb[b0]) * frac[i];
        const float hiV = hiDb[b0] + (hiDb[b1] - hiDb[b0]) * frac[i];
        const float x = r.x + t * r.w;
        lo[i] = ImVec2(x, dbToY(loV, r));
        hi[i] = ImVec2(x, dbToY(hiV, r));
    }
    const ImU32 fillCol = ac(color, 0.14f);
    const ImU32 edgeCol = ac(color, 0.30f);
    for (int i = 0; i < steps; ++i)
        dl->AddQuadFilled(lo[i], hi[i], hi[i + 1], lo[i + 1], fillCol);
    dl->AddPolyline(lo, steps + 1, edgeCol, 0, 0.8f);
    dl->AddPolyline(hi, steps + 1, edgeCol, 0, 0.8f);
}

/* WP-101: shared UI-bin grid (same size as DpfVizStage::kBins). */
constexpr int kVizBins = 1025;

/* Resample a dB envelope in the log-frequency domain. `alpha` > 1 moves the
 * peaks up, < 1 down; clamped to the same [0.25, 4.0] range as the DSP. */
void warpEnvelopeDb(const float* srcDb, float alpha, float* dstDb)
{
    alpha = clampf(alpha, 0.25f, 4.0f);
    const float inv = 1.0f / alpha;
    for (int b = 0; b < kVizBins; ++b)
    {
        const float pos = static_cast<float>(b) * inv;
        if (pos <= 0.0f)
        {
            dstDb[b] = srcDb[0];
        }
        else if (pos >= static_cast<float>(kVizBins - 1))
        {
            dstDb[b] = srcDb[kVizBins - 1];
        }
        else
        {
            const int b0 = static_cast<int>(pos);
            const float fr = pos - static_cast<float>(b0);
            dstDb[b] = srcDb[b0] + (srcDb[b0 + 1] - srcDb[b0]) * fr;
        }
    }
}

/* Mean level of an envelope over 100..5000 Hz (bin grid from `sr`). */
float bandMeanDb(const float* db, double sr)
{
    const float binHz = static_cast<float>(sr)
                      / (2.0f * static_cast<float>(kVizBins - 1));
    double sum = 0.0;
    int cnt = 0;
    for (int b = 1; b < kVizBins; ++b)
    {
        const float f = static_cast<float>(b) * binHz;
        if (f < 100.0f || f > 5000.0f)
            continue;
        sum += static_cast<double>(db[b]);
        ++cnt;
    }
    return (cnt > 0) ? static_cast<float>(sum / static_cast<double>(cnt)) : 0.0f;
}

/* WP-101: geometric warp range over all active voices, covering the global
 * Formant Shift and the per-voice Humanizer Formant Spread. Pure UI math. */
void computeVoiceWarpRange(const PL_UiState& ui, int fmode, float formantShift,
                           float humAmt, float humSpreadPct,
                           float fallbackFactor,
                           float* outCenter, float* outMin, float* outMax)
{
    if (fmode == 2)
    {
        *outCenter = 1.0f;
        *outMin = 1.0f;
        *outMax = 1.0f;
        return;
    }

    float minA = 1.0e9f;
    float maxA = 0.0f;
    double logSum = 0.0;
    int n = 0;
    for (int v = 0; v < PL_MAX_VOICES; ++v)
    {
        if (ui.voiceState[v] == PL_VOICE_IDLE || !(ui.voiceFactor[v] > 0.0f))
            continue;
        const float fac = ui.voiceFactor[v];
        const float shiftAlpha = (formantShift < 0.9999f)
            ? std::pow(fac, 1.0f - formantShift) : 1.0f;
        const float spreadScale =
            (v < PL_HUMANIZE_MAX_VOICES && humAmt > 1.0e-4f
             && humSpreadPct > 1.0e-4f)
                ? (1.0f + 0.01f * ui.voiceHumFormantPct[v]) : 1.0f;
        const float a = clampf(shiftAlpha * spreadScale, 0.25f, 4.0f);
        if (a < minA)
            minA = a;
        if (a > maxA)
            maxA = a;
        logSum += std::log(static_cast<double>(a));
        ++n;
    }

    if (n == 0)
    {
        const float shiftAlpha = std::pow(fallbackFactor, 1.0f - formantShift);
        const float a = clampf(shiftAlpha, 0.25f, 4.0f);
        *outCenter = a;
        *outMin = a;
        *outMax = a;
        return;
    }

    *outMin = minA;
    *outMax = maxA;
    *outCenter = std::exp(static_cast<float>(logSum / static_cast<double>(n)));
}

/* Sample five geometric warp points between minA and maxA and take the
 * bin-wise min/max around the center curve. */
void buildFormantCorridor(const float* baseDb, float minA, float maxA,
                          const float* centerDb, float* loDb, float* hiDb)
{
    float warped[kVizBins];
    for (int b = 0; b < kVizBins; ++b)
    {
        loDb[b] = 1.0e9f;
        hiDb[b] = -1.0e9f;
    }
    for (int s = 0; s <= 4; ++s)
    {
        const float a = minA * std::pow(maxA / minA,
                                        static_cast<float>(s) / 4.0f);
        warpEnvelopeDb(baseDb, a, warped);
        for (int b = 0; b < kVizBins; ++b)
        {
            loDb[b] = std::min(loDb[b], warped[b]);
            hiDb[b] = std::max(hiDb[b], warped[b]);
        }
    }
    for (int b = 0; b < kVizBins; ++b)
    {
        loDb[b] = std::min(loDb[b], centerDb[b]);
        hiDb[b] = std::max(hiDb[b], centerDb[b]);
    }
}

} // namespace

/* WP-91: pure Pitch Min/Max geometry (see header). Clamps to the visible
 * log-frequency axis, swaps reversed bounds and falls back to A4 = 440 Hz. */
DpfVizStage::PitchBounds DpfVizStage::computePitchBounds(float minHz,
                                                         float maxHz,
                                                         float a4)
{
    PitchBounds pb {};
    pb.valid = true;

    if (!std::isfinite(a4) || a4 <= 0.0f)
        a4 = 440.0f;
    if (!std::isfinite(minHz))
        minHz = kFMin;
    if (!std::isfinite(maxHz))
        maxHz = kFMax;
    if (minHz > maxHz)
    {
        const float tmp = minHz;
        minHz = maxHz;
        maxHz = tmp;
    }

    pb.minHz = clampf(minHz, kFMin, kFMax);
    pb.maxHz = clampf(maxHz, kFMin, kFMax);
    if (pb.minHz > pb.maxHz)
        pb.minHz = pb.maxHz;

    pb.minMidi = 69.0f + 12.0f * std::log2(pb.minHz / a4);
    pb.maxMidi = 69.0f + 12.0f * std::log2(pb.maxHz / a4);
    pb.minFrac = std::log(pb.minHz / kFMin) / std::log(kFMax / kFMin);
    pb.maxFrac = std::log(pb.maxHz / kFMin) / std::log(kFMax / kFMin);
    return pb;
}

DpfVizStage::DpfVizStage()
{
    for (int b = 0; b < kBins; ++b)
    {
        specInDb_[b] = kDbMin;
        specOutDb_[b] = kDbMin;
        specInSm_[b] = kDbMin;
        specOutSm_[b] = kDbMin;
        envSrcRawDb_[b] = kDbMin;
        envSrcSm_[b] = kDbMin;
        envTargetRawDb_[b] = kDbMin;
        envTargetSm_[b] = kDbMin;
        envBandLoRawDb_[b] = kDbMin;
        envBandHiRawDb_[b] = kDbMin;
        envBandLoSm_[b] = kDbMin;
        envBandHiSm_[b] = kDbMin;
    }
}

DpfVizStage::~DpfVizStage()
{
    if (rfft_ != nullptr)
        pl_rfft_destroy(&rfft_);
    if (cepFormant_ != nullptr)
        pl_formant_destroy(&cepFormant_);
    /* The GL context may already be gone when the UI object is destroyed;
     * leaking one small texture is safer than calling GL without a context. */
    tex_ = 0;
}

void DpfVizStage::setTab(int t)
{
    if (t < 0) t = 0;
    if (t >= TabCount) t = TabCount - 1;
    tab_ = t;
}

/* WP-89: release an open split-line host edit exactly once. Used both when
 * the drag ends normally and when the line disappears (motor or tab change)
 * mid-drag, so vizBeginEdit/vizEndEdit stay strictly paired. */
void DpfVizStage::cancelSplitDrag(DpfVizHost& host)
{
    if (splitDragging_)
    {
        splitDragging_ = false;
        host.vizEndEdit(PL_PARAM_MULTIRES_SPLIT_HZ);
    }
}

/* WP-89: lazy UI-thread cepstrum estimator for the Phase Vocoder motor. */
void DpfVizStage::ensureCepFormant(double sr)
{
    if (cepFormant_ == nullptr)
    {
        cepFormant_ = pl_formant_create(kFftSize, 1);
        cepFormantSr_ = -1.0;
    }
    if (cepFormant_ != nullptr && sr != cepFormantSr_)
    {
        pl_formant_set_sample_rate(cepFormant_, static_cast<float>(sr));
        cepFormantSr_ = sr;
    }
}

void DpfVizStage::pushHistory(const PL_UiState& ui, float, float a4)
{
    PitchSample s {};
    s.inF0 = ui.f0;
    s.confidence = ui.confidence;
    s.voiced = ui.voiced;
    s.refF0 = ui.refF0;
    s.refActive = ui.refActive;
    s.voiceActive = ui.activeVoices;
    const double a4d = (a4 > 0.0f) ? static_cast<double>(a4) : 440.0;
    for (int v = 0; v < 16; ++v)
    {
        s.voiceMidi[v] = -1.0f;
        s.midiNote[v] = -1;
        s.voiceOutMidi[v] = -1.0f;
        if (ui.voiceState[v] != 0 && ui.voiceNote[v] >= 0)
        {
            s.voiceMidi[v] = static_cast<float>(ui.voiceNote[v]);
            s.midiNote[v] = static_cast<int8_t>(ui.voiceNote[v]);
        }
        /* Paket I.4: true continuous output pitch, including glide, pitch
         * wheel and per-voice vibrato. */
        if (ui.voiced && ui.f0 > 0.0f && ui.voiceFactor[v] > 0.0f
            && ui.voiceState[v] != PL_VOICE_IDLE
            && ui.voiceState[v] != PL_VOICE_PRIMING)
            s.voiceOutMidi[v] = static_cast<float>(hzToMidi(
                static_cast<double>(ui.f0) * static_cast<double>(ui.voiceFactor[v]),
                a4d));
    }

    const Theme& t = theme();
    (void)t;
    s.percHit = 0;
    hist_[histWrite_] = s;
    histWrite_ = (histWrite_ + 1) % kHistoryCapacity;
    if (histCount_ < kHistoryCapacity)
        ++histCount_;
}

void DpfVizStage::ensureFft()
{
    if (rfft_ != nullptr)
        return;
    if (pl_rfft_create(&rfft_, kFftSize) != 1)
    {
        rfft_ = nullptr;
        return;
    }
    for (int i = 0; i < kFftSize; ++i)
        window_[i] = 0.5f - 0.5f * std::cos(2.0f * kPi * static_cast<float>(i)
                                           / static_cast<float>(kFftSize - 1));
}

void DpfVizStage::rebuildTables(double sr)
{
    if (sr != tableSr_)
    {
        const double ratio = static_cast<double>(kFMax / kFMin);
        for (int i = 0; i <= 280; ++i)
        {
            const float t = static_cast<float>(i) / 280.0f;
            const float f = kFMin * static_cast<float>(std::pow(ratio, t));
            const float binF = f * static_cast<float>(kFftSize)
                             / static_cast<float>(sr);
            int b0 = static_cast<int>(binF);
            b0 = (b0 < 0) ? 0 : ((b0 >= kBins) ? kBins - 1 : b0);
            const int b1 = std::min(b0 + 1, kBins - 1);
            specCurveBin0_[i] = static_cast<float>(b0);
            specCurveBin1_[i] = static_cast<float>(b1);
            specCurveFrac_[i] = std::max(0.0f, binF - static_cast<float>(b0));
        }

        for (int y = 0; y < kWfH; ++y)
        {
            const float t = static_cast<float>(y) / static_cast<float>(kWfH - 1);
            const float f = kFMin * static_cast<float>(std::pow(ratio, t));
            int b0 = static_cast<int>(f * static_cast<float>(kFftSize)
                                      / static_cast<float>(sr));
            b0 = (b0 < 0) ? 0 : ((b0 >= kBins) ? kBins - 1 : b0);
            wfBin_[y] = b0;
        }

        for (int b = 0; b < 40; ++b)
        {
            const float f0 = 40.0f * std::pow(400.0f,
                static_cast<float>(b) / 40.0f);
            const float f1 = 40.0f * std::pow(400.0f,
                static_cast<float>(b + 1) / 40.0f);
            int bin0 = static_cast<int>(f0 * static_cast<float>(kFftSize)
                                        / static_cast<float>(sr));
            int bin1 = static_cast<int>(f1 * static_cast<float>(kFftSize)
                                        / static_cast<float>(sr));
            bin0 = (bin0 < 0) ? 0 : ((bin0 >= kBins) ? kBins - 1 : bin0);
            bin1 = (bin1 < bin0) ? bin0 : ((bin1 >= kBins) ? kBins - 1 : bin1);
            xrayBandBin0_[b] = bin0;
            xrayBandBin1_[b] = bin1;
        }
        tableSr_ = sr;
    }

    if (sr != deemphSr_)
    {
        const float pre = static_cast<float>(pl_lpc_preemphasis_alpha(sr));
        for (int b = 0; b < kBins; ++b)
        {
            const float w = kPi * 2.0f * static_cast<float>(b)
                          / static_cast<float>(kFftSize);
            const float re = 1.0f - pre * std::cos(w);
            const float im = pre * std::sin(w);
            const float dm = std::max(std::sqrt(re * re + im * im), 1.0e-6f);
            deemphDb_[b] = 20.0f * std::log10(dm);
        }
        deemphSr_ = sr;
    }
}

void DpfVizStage::computeLpcEnvelopeDb(const float* k, int order, double sr,
                                       float mixEff, float deemphWeight,
                                       float* outBinsDb)
{
    if (k == nullptr || outBinsDb == nullptr || sr <= 0.0)
        return;
    order = (order < 1) ? 1 : ((order > 64) ? 64 : order);

    /* Step-up: Reflexions- -> Direktform A(z) = 1 - sum a_j z^-j
     * (same convention as src/gui/SpectrumAnalyzer.cpp and lpc_from_reflection). */
    float cur[65] = {};
    float nxt[65] = {};
    cur[0] = 1.0f;
    for (int i = 1; i <= order; ++i)
    {
        for (int j = 0; j <= order; ++j)
            nxt[j] = cur[j];
        nxt[i] = k[i - 1];
        for (int j = 1; j < i; ++j)
            nxt[j] = cur[j] - k[i - 1] * cur[i - j];
        std::memcpy(cur, nxt, sizeof(float) * static_cast<size_t>(order + 1));
    }

    /* WP-101: pole damping with the same mix curve as the audio path. */
    float work[kFftSize] = {};
    work[0] = 1.0f;
    {
        float gk = mixEff;
        for (int i = 1; i <= order; ++i)
        {
            work[i] = -cur[i] * gk;
            gk *= mixEff;
        }
    }

    float_complex spec[kBins];
    pl_rfft_forward(rfft_, work, spec);

    for (int b = 0; b < kBins; ++b)
    {
        const float mag = std::max(std::abs(spec[b]), 1.0e-12f);
        const float db = -20.0f * std::log10(mag) - deemphWeight * deemphDb_[b];
        outBinsDb[b] = clampf(db, -120.0f, 60.0f);
    }
}

void DpfVizStage::decayToFloor(float alpha)
{
    for (int b = 0; b < kBins; ++b)
    {
        specInSm_[b] += (kDbMin - specInSm_[b]) * alpha;
        specOutSm_[b] += (kDbMin - specOutSm_[b]) * alpha;
        envSrcSm_[b] += (kDbMin - envSrcSm_[b]) * alpha;
        envTargetSm_[b] += (kDbMin - envTargetSm_[b]) * alpha;
        envBandLoSm_[b] += (kDbMin - envBandLoSm_[b]) * alpha;
        envBandHiSm_[b] += (kDbMin - envBandHiSm_[b]) * alpha;
    }
    bandSmActive_ = false;
}

/* WP-81g: a formant envelope that has decayed to the floor must not be drawn
 * as a flat line glued to the bottom border. */
bool DpfVizStage::envelopeVisible(const float* db) const
{
    for (int b = 0; b < kBins; ++b)
        if (db[b] > kDbMin + 0.5f)
            return true;
    return false;
}

bool DpfVizStage::allAtFloor() const
{
    for (int b = 0; b < kBins; ++b)
    {
        if (std::fabs(specInSm_[b] - kDbMin) > 0.1f
            || std::fabs(specOutSm_[b] - kDbMin) > 0.1f
            || std::fabs(envSrcSm_[b] - kDbMin) > 0.1f
            || std::fabs(envTargetSm_[b] - kDbMin) > 0.1f)
            return false;
    }
    return true;
}

void DpfVizStage::computeSpectra(DpfVizHost& host, const PL_UiState& ui)
{
    ensureFft();
    if (rfft_ == nullptr)
        return;

    const DpfTelemetryBridge* tel = host.vizTelemetry();
    if (tel == nullptr)
        return;

    const double sr = std::max(8000.0, host.vizSampleRate());
    rebuildTables(sr);

    const uint32_t wp = tel->writePosition();
    const double now = stageNow();
    const float dt = clampf(lastDt_, 0.001f, 0.25f);
    const float alpha = 1.0f - std::exp(-dt / 0.10f);

    if (wp != lastSpecWritePos_)
    {
        lastSpecWritePos_ = wp;
        lastAudioTime_ = now;
        curvesAtFloor_ = false;

        std::memset(fftIn_, 0, sizeof(fftIn_));
        std::memset(fftOut_, 0, sizeof(fftOut_));
        if (tel->copyRecent(fftIn_, fftOut_, kFftSize, 8192u) == 0)
            return;  /* ring not primed yet */

        float_complex specIn[kBins];
        float_complex specOut[kBins];
        for (int i = 0; i < kFftSize; ++i)
        {
            fftIn_[i] *= window_[i];
            fftOut_[i] *= window_[i];
        }
        pl_rfft_forward(rfft_, fftIn_, specIn);
        pl_rfft_forward(rfft_, fftOut_, specOut);

        const float norm = static_cast<float>(kFftSize) * 0.25f;
        float magIn[kBins];
        float magInMax = 0.0f;
        for (int b = 0; b < kBins; ++b)
        {
            const float mIn = std::abs(specIn[b]);
            magIn[b] = mIn;
            if (mIn > magInMax)
                magInMax = mIn;
            specInDb_[b] = static_cast<float>(20.0 * std::log10(
                std::max(mIn / norm, 1e-6f)));
            specOutDb_[b] = static_cast<float>(20.0 * std::log10(
                std::max(std::abs(specOut[b]) / norm, 1e-6f)));
        }
        haveSpectrum_ = true;

        if (!specSmoothInit_)
        {
            std::memcpy(specInSm_, specInDb_, sizeof(specInSm_));
            std::memcpy(specOutSm_, specOutDb_, sizeof(specOutSm_));
            specSmoothInit_ = true;
        }
        else
        {
            for (int b = 0; b < kBins; ++b)
            {
                specInSm_[b] += (specInDb_[b] - specInSm_[b]) * alpha;
                specOutSm_[b] += (specOutDb_[b] - specOutSm_[b]) * alpha;
            }
        }

        /* WP-89: the formant analyzer follows the active engine. The Phase
         * Vocoder uses pl_formant (cepstrum), all other motors use LPC. A
         * vocoder <-> non-vocoder switch invalidates the smoothers so the
         * old curve never lingers. */
        const int motor = static_cast<int>(
            host.vizParam(PL_PARAM_ENGINE_MOTOR) + 0.5f);
        const bool isVocoder = (motor == 0);
        if (lastEnvMotor_ >= 0 && ((lastEnvMotor_ == 0) != isVocoder))
        {
            envSmoothInit_ = false;
            targetSmInit_ = false;
            bandSmActive_ = false;
        }
        lastEnvMotor_ = motor;

        /* Formant envelopes: only on the spectrum tab, only with a formant
         * mode that produces a curve, and only while a voice is actually
         * active. WP-81g: in silence or on unvoiced noise the frozen last
         * vowel shape used to be re-calibrated against the live noise floor
         * and floated up and down; the curves now fade out instead. WP-89:
         * requiring activeVoices > 0 also stops Src/NN floating as a ghost
         * after all MIDI keys are released while the mic keeps singing. */
        bool envValid = false;
        bool targetValid = false;
        bool nnValid = false;
        bool corridorThisFrame = false;
        nnActive_ = false;
        const bool voiceActive = (ui.voiced != 0) && (ui.f0 > 0.0f)
                              && (ui.activeVoices > 0);
        if (tab_ == TabSpectrum)
        {
            const int fmode = static_cast<int>(
                host.vizParam(PL_PARAM_FORMANT_MODE) + 0.5f);
            const int fmodel = static_cast<int>(
                host.vizParam(PL_PARAM_FORMANT_MODEL) + 0.5f);
            const float mix = clampf(host.vizParam(PL_PARAM_FORMANT_MIX) * 0.01f,
                                     0.0f, 1.0f);
            const float shift = clampf(host.vizParam(PL_PARAM_FORMANT_SHIFT) * 0.01f,
                                       0.0f, 1.0f);
            const float humAmt = clampf(
                host.vizParam(PL_PARAM_HUMANIZE_AMOUNT) * 0.01f, 0.0f, 1.0f);
            const float humSpreadPct = clampf(
                host.vizParam(PL_PARAM_HUMANIZE_FORMANT_SPREAD), 0.0f, 50.0f);
            /* WP-81f / WP-103: The violet NN-k64 curve only exists for
             * "Formant = Preserve" with an NN model (excluding Classic LPC
             * at 0 and Cepstrum LPC at the last choice index). */
            const PL_ParamDesc* fmDesc = pl_params_at(PL_PARAM_FORMANT_MODEL);
            const int cepsIdx = (fmDesc != nullptr && fmDesc->nChoices > 1)
                                    ? (fmDesc->nChoices - 1) : -1;
            const bool nnCurveAllowed = !isVocoder
                                      && (fmode == 1 && fmodel > 0
                                          && fmodel != cepsIdx);
            const float fallbackFactor = (ui.effectiveFactor > 0.0f)
                ? ui.effectiveFactor : 1.0f;
            float centerA = 1.0f;
            float minA = 1.0f;
            float maxA = 1.0f;
            float baseTgt[kBins];

            computeVoiceWarpRange(ui, fmode, shift, humAmt, humSpreadPct,
                                  fallbackFactor, &centerA, &minA, &maxA);
            const bool corridorWanted = (fmode == 1) && (mix > 0.01f)
                                     && ((maxA - minA) > 0.005f);

            if (isVocoder)
            {
                /* Phase Vocoder: the engine runs the cepstrum formant stage,
                 * not LPC. Estimate the same envelope on the UI thread from
                 * the already-computed input frame (zero audio CPU). */
                const bool cepActive = (fmode != 0)
                                     && (showSrcK_ || showNnK_)
                                     && (ui.activeVoices > 0)
                                     && (magInMax / norm > 1.0e-4f);
                if (cepActive)
                {
                    ensureCepFormant(sr);
                    if (cepFormant_ != nullptr)
                    {
                        /* WP-90b: keep the drawn cepstrum envelope 1:1 in
                         * step with the DSP engine on high vocals. */
                        pl_formant_set_f0(cepFormant_,
                                          (ui.voiced != 0 && ui.f0 > 0.0f)
                                              ? ui.f0 : 0.0f);
                        pl_formant_estimate(cepFormant_, 0, magIn);
                        const float* env = pl_formant_envelope(cepFormant_, 0);
                        if (env != nullptr)
                        {
                            for (int b = 0; b < kBins; ++b)
                            {
                                const float db = static_cast<float>(
                                    20.0 * std::log10(
                                        std::max(env[b] / norm, 1e-6f)));
                                envSrcRawDb_[b] = clampf(db, kDbMin, kDbMax);
                            }
                            envValid = true;

                            /* WP-101: violet Target curve = effective applied
                             * cepstrum envelope after Formant Depth & Shift. */
                            const float srcMean = bandMeanDb(envSrcRawDb_, sr);
                            if (fmode == 1)
                            {
                                for (int b = 0; b < kBins; ++b)
                                    baseTgt[b] = clampf(
                                        srcMean + mix * (envSrcRawDb_[b]
                                                         - srcMean),
                                        kDbMin, kDbMax);
                                warpEnvelopeDb(baseTgt, centerA, envTargetRawDb_);
                                targetValid = true;
                                if (corridorWanted)
                                {
                                    buildFormantCorridor(baseTgt, minA, maxA,
                                                         envTargetRawDb_,
                                                         envBandLoRawDb_,
                                                         envBandHiRawDb_);
                                    corridorThisFrame = true;
                                }
                            }
                            else
                            {
                                const float rem = 1.0f - mix;
                                for (int b = 0; b < kBins; ++b)
                                    envTargetRawDb_[b] = clampf(
                                        srcMean + rem * (envSrcRawDb_[b]
                                                         - srcMean),
                                        kDbMin, kDbMax);
                                targetValid = true;
                            }
                        }
                    }
                }
            }
            else if (voiceActive && fmode != 0 && (showSrcK_ || showNnK_))
            {
                float srcK[64] = {};
                float nnK[64] = {};
                float factor = 1.0f;
                const int nk = tel->getFormantDiag(srcK, nnK, 64, &factor);
                if (nk > 0)
                {
                    if (nnCurveAllowed)
                    {
                        for (int i = 0; i < nk && i < 64; ++i)
                            if (std::fabs(nnK[i]) > 1.0e-6f)
                                nnValid = true;
                    }

                    const int order = std::min(nk, 64);
                    computeLpcEnvelopeDb(srcK, order, sr, 1.0f, 1.0f,
                                         envSrcRawDb_);

                    /* One shared offset against the input spectrum so the
                     * Src vs NN level difference stays visible. */
                    double sum = 0.0;
                    int cnt = 0;
                    for (int b = 1; b < kBins; ++b)
                    {
                        const float f = static_cast<float>(b)
                                      * static_cast<float>(sr)
                                      / static_cast<float>(kFftSize);
                        if (f < 100.0f || f > 5000.0f)
                            continue;
                        sum += static_cast<double>(specInDb_[b])
                             - static_cast<double>(envSrcRawDb_[b]);
                        ++cnt;
                    }
                    const float off = (cnt > 0)
                        ? static_cast<float>(sum / cnt) : 0.0f;
                    for (int b = 0; b < kBins; ++b)
                        envSrcRawDb_[b] += off;

                    envValid = true;

                    /* WP-101: effective applied curve in the LPC path. */
                    const bool useNn = nnCurveAllowed && nnValid;
                    const float* baseK = useNn ? nnK : srcK;
                    const float srcMean = bandMeanDb(envSrcRawDb_, sr);
                    if (fmode == 1)
                    {
                        const float mixEff = static_cast<float>(
                            pl_lpc_mix_curve(static_cast<double>(mix)));
                        computeLpcEnvelopeDb(baseK, order, sr, mixEff, mix,
                                             baseTgt);
                        const float tgtMean = bandMeanDb(baseTgt, sr);
                        const float levelShift = useNn
                            ? (off * mix + (srcMean - tgtMean) * (1.0f - mix))
                            : (srcMean - tgtMean);
                        for (int b = 0; b < kBins; ++b)
                            baseTgt[b] += levelShift;
                        warpEnvelopeDb(baseTgt, centerA, envTargetRawDb_);
                        targetValid = true;
                        nnActive_ = useNn;
                        if (corridorWanted)
                        {
                            buildFormantCorridor(baseTgt, minA, maxA,
                                                 envTargetRawDb_,
                                                 envBandLoRawDb_,
                                                 envBandHiRawDb_);
                            corridorThisFrame = true;
                        }
                    }
                    else /* fmode == 2 (Flatten) */
                    {
                        const float remMix = 1.0f - mix;
                        const float remEff = static_cast<float>(
                            pl_lpc_mix_curve(static_cast<double>(remMix)));
                        computeLpcEnvelopeDb(srcK, order, sr, remEff, remMix,
                                             envTargetRawDb_);
                        const float tgtMean = bandMeanDb(envTargetRawDb_, sr);
                        const float levelShift = srcMean - tgtMean;
                        for (int b = 0; b < kBins; ++b)
                            envTargetRawDb_[b] += levelShift;
                        targetValid = true;
                    }
                    (void)factor;
                }
            }

            if (envValid)
            {
                if (!envSmoothInit_)
                {
                    std::memcpy(envSrcSm_, envSrcRawDb_, sizeof(envSrcSm_));
                    envSmoothInit_ = true;
                }
                else
                {
                    for (int b = 0; b < kBins; ++b)
                        envSrcSm_[b] += (envSrcRawDb_[b] - envSrcSm_[b])
                                      * alpha;
                }
            }

            /* WP-101: violet Target curve smoothing (same 1-pole as Src). */
            if (targetValid)
            {
                if (!targetSmInit_)
                {
                    std::memcpy(envTargetSm_, envTargetRawDb_,
                                sizeof(envTargetSm_));
                    targetSmInit_ = true;
                }
                else
                {
                    for (int b = 0; b < kBins; ++b)
                        envTargetSm_[b] += (envTargetRawDb_[b] - envTargetSm_[b])
                                         * alpha;
                }
            }
            else
            {
                for (int b = 0; b < kBins; ++b)
                    envTargetSm_[b] += (kDbMin - envTargetSm_[b]) * alpha;
            }

            /* WP-101: Multi-Voice Formant Corridor smoothing. */
            if (corridorThisFrame)
            {
                if (!bandSmActive_)
                {
                    std::memcpy(envBandLoSm_, envBandLoRawDb_,
                                sizeof(envBandLoSm_));
                    std::memcpy(envBandHiSm_, envBandHiRawDb_,
                                sizeof(envBandHiSm_));
                    bandSmActive_ = true;
                }
                else
                {
                    for (int b = 0; b < kBins; ++b)
                    {
                        envBandLoSm_[b] += (envBandLoRawDb_[b] - envBandLoSm_[b])
                                         * alpha;
                        envBandHiSm_[b] += (envBandHiRawDb_[b] - envBandHiSm_[b])
                                         * alpha;
                    }
                }
            }
            else
            {
                for (int b = 0; b < kBins; ++b)
                {
                    envBandLoSm_[b] += (kDbMin - envBandLoSm_[b]) * alpha;
                    envBandHiSm_[b] += (kDbMin - envBandHiSm_[b]) * alpha;
                }
                bandSmActive_ = false;
            }
        }
        if (!envValid)
        {
            for (int b = 0; b < kBins; ++b)
                envSrcSm_[b] += (kDbMin - envSrcSm_[b]) * alpha;
        }
    }
    else if (!curvesAtFloor_ && now - lastAudioTime_ > 0.10)
    {
        /* Audio stopped / host paused: no FFT work, just glide to the floor
         * and then do nothing until new audio arrives. */
        decayToFloor(alpha);
        if (allAtFloor())
            curvesAtFloor_ = true;
    }
}

void DpfVizStage::ensureWaterfallTexture()
{
    if (tex_ != 0 || texFailed_)
        return;
    GLuint id = 0;
    glGenTextures(1, &id);
    if (id == 0)
    {
        texFailed_ = true;
        return;
    }
    tex_ = static_cast<uint32_t>(id);
    std::memset(column_, 0, sizeof(column_));
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    std::vector<unsigned char> zero(static_cast<size_t>(kWfW * kWfH * 3), 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, kWfW, kWfH, 0, GL_RGB,
                 GL_UNSIGNED_BYTE, zero.data());
}

ImU32 DpfVizStage::waterfallColor(float t01) const
{
    t01 = clampf(t01, 0.0f, 1.0f);
    static const float stops[5] = { 0.0f, 0.25f, 0.5f, 0.75f, 1.0f };
    static const int rgb[5][3] = {
        { 0x0C, 0x0F, 0x14 },
        { 0x16, 0x4E, 0x63 },
        { 0x22, 0xD3, 0xEE },
        { 0xF5, 0x9E, 0x0B },
        { 0xFF, 0xFF, 0xFF }
    };
    int i = 0;
    while (i < 3 && t01 > stops[i + 1])
        ++i;
    const float f = (t01 - stops[i]) / (stops[i + 1] - stops[i]);
    return IM_COL32(static_cast<int>(lerp(static_cast<float>(rgb[i][0]),
                                          static_cast<float>(rgb[i + 1][0]), f)),
                    static_cast<int>(lerp(static_cast<float>(rgb[i][1]),
                                          static_cast<float>(rgb[i + 1][1]), f)),
                    static_cast<int>(lerp(static_cast<float>(rgb[i][2]),
                                          static_cast<float>(rgb[i + 1][2]), f)),
                    255);
}

void DpfVizStage::uploadWaterfallColumn(DpfVizHost& host, int source)
{
    ensureWaterfallTexture();
    if (tex_ == 0 || rfft_ == nullptr)
        return;

    const double sr = std::max(8000.0, host.vizSampleRate());
    rebuildTables(sr);
    const DpfTelemetryBridge* tel = host.vizTelemetry();
    std::memset(fftIn_, 0, sizeof(fftIn_));
    std::memset(fftOut_, 0, sizeof(fftOut_));
    if (tel != nullptr)
        tel->copyRecent(fftIn_, fftOut_, kFftSize, 8192u);

    const float* src = fftOut_;
    if (source == 1)
        src = fftIn_;

    if (source == 2)
    {
        for (int i = 0; i < kFftSize; ++i)
            fftIn_[i] = fftOut_[i] - fftIn_[i];
        src = fftIn_;
    }

    float_complex spec[kFftSize / 2 + 1];
    for (int i = 0; i < kFftSize; ++i)
        fftIn_[i] = src[i] * window_[i];
    pl_rfft_forward(rfft_, fftIn_, spec);

    for (int y = 0; y < kWfH; ++y)
    {
        const int b0 = wfBin_[y];
        const float mag = std::abs(spec[b0]);
        const float db = static_cast<float>(20.0 * std::log10(std::max(mag / (0.5f * kFftSize), 1e-6f)));
        const ImU32 col = waterfallColor((db - kDbMin) / (kDbMax - kDbMin));
        const int row = kWfH - 1 - y;  /* GL row 0 == top in ImGui */
        column_[row * 3 + 0] = static_cast<unsigned char>((col >> IM_COL32_R_SHIFT) & 0xFF);
        column_[row * 3 + 1] = static_cast<unsigned char>((col >> IM_COL32_G_SHIFT) & 0xFF);
        column_[row * 3 + 2] = static_cast<unsigned char>((col >> IM_COL32_B_SHIFT) & 0xFF);
    }

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tex_));
    glTexSubImage2D(GL_TEXTURE_2D, 0, texWrite_, 0, 1, kWfH, GL_RGB,
                    GL_UNSIGNED_BYTE, column_);
    texWrite_ = (texWrite_ + 1) % kWfW;
}

void DpfVizStage::drawStageHeader(DpfVizHost& host, ImVec2 pos, ImVec2 size)
{
    (void)host;
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const char* const tabs[TabCount] =
        { "Pitch & Piano", "Spectrum & Formant", "Waterfall", "Engine X-Ray" };
    const char* const tabsShort[TabCount] =
        { "Pitch", "Spectrum", "Waterfall", "X-Ray" };
    const bool narrow = size.x < 900.0f;
    float x = pos.x + 12.0f;
    ImGui::PushID("stageTabs");
    for (int i = 0; i < TabCount; ++i)
    {
        const char* const tabLabel = narrow ? tabsShort[i] : tabs[i];
        const float w = textWidth(tabLabel, 11.5f, uiFont()) + 18.0f;
        ImGui::PushID(i);
        if (segButton(dl, "##tab", ImVec2(x, pos.y + 7.0f),
                      ImVec2(w, 26.0f), tabLabel, tab_ == i, t.cyan))
            setTab(i);
        ImGui::PopID();
        x += w + 2.0f;
    }
    ImGui::PopID();

    /* Subtle divider under the 40 px header band. */
    dl->AddLine(ImVec2(pos.x + 1.0f, pos.y + 40.0f),
                ImVec2(pos.x + size.x - 1.0f, pos.y + 40.0f),
                ac(t.border, 0.7f), 1.0f);

    /* Contextual tools on the right. */
    const float right = pos.x + size.x - 12.0f;
    if (tab_ == TabPitch)
    {
        /* Paket I.4: four coloured layer toggles (same pill style as the
         * Spectrum tab), followed by the muted history hint on the left. */
        const char* const labels[4] = { "In 1", "In 2", "MIDI", "Voices" };
        const ImU32 cols[4] = { t.cyan, t.blue, t.amber, t.emerald };
        bool* states[4] = { &showPitchIn1_, &showPitchIn2_,
                            &showPitchMidi_, &showPitchVoices_ };
        float pillsW = 0.0f;
        for (int i = 0; i < 4; ++i)
            pillsW += textWidth(labels[i], 9.5f) + 14.0f + 4.0f;
        float lx = right - pillsW;
        if (lx < pos.x + 12.0f)
            lx = pos.x + 12.0f;

        if (!narrow)
        {
            const char* const hint = "6 s History · Clickable keyboard";
            const float tw = textWidth(hint, 10.0f, monoFont());
            if (lx - tw - 12.0f > pos.x + 12.0f)
                text(dl, ImVec2(lx - tw - 12.0f, pos.y + 14.0f),
                     t.textMuted, hint, 10.0f, monoFont());
        }

        ImGui::PushID("pitchLayers");
        for (int i = 0; i < 4; ++i)
        {
            const float pw = textWidth(labels[i], 9.5f) + 14.0f;
            ImGui::PushID(i);
            if (segButton(dl, "##pill", ImVec2(lx, pos.y + 9.0f),
                          ImVec2(pw, 22.0f), labels[i], *states[i], cols[i]))
                *states[i] = !*states[i];
            ImGui::PopID();
            lx += pw + 4.0f;
        }
        ImGui::PopID();
    }
    else if (tab_ == TabSpectrum)
    {
        const char* const bins[3] = { "Off", "Collisions", "All Bins" };
        const float binsW = narrow ? 150.0f : 210.0f;
        const float binsLabelW = textWidth("FFT Bins:", 10.0f, monoFont()) + 6.0f;
        const int motor = static_cast<int>(
            host.vizParam(PL_PARAM_ENGINE_MOTOR) + 0.5f);
        const bool isVocoder = (motor == 0);
        const int fmode = static_cast<int>(
            host.vizParam(PL_PARAM_FORMANT_MODE) + 0.5f);
        const int fmodel = static_cast<int>(
            host.vizParam(PL_PARAM_FORMANT_MODEL) + 0.5f);
        /* WP-101 / WP-103: pill 4 is NN-k64 on an active LPC NN model,
         * otherwise the effective applied Target curve. Pill 3 distinguishes
         * Cepstrum LPC (Ceps-k64) from Classic LPC (Src-k64). */
        const PL_ParamDesc* fmDesc = pl_params_at(PL_PARAM_FORMANT_MODEL);
        const int cepsIdx = (fmDesc != nullptr && fmDesc->nChoices > 1)
                                ? (fmDesc->nChoices - 1) : -1;
        const bool isCepsLpc = !isVocoder && (fmode == 1 && fmodel == cepsIdx);
        const bool nnLabel = !isVocoder && (fmode == 1 && fmodel > 0
                                            && fmodel != cepsIdx);
        const char* const legend[4] = {
            "In", "Out",
            isVocoder ? "Cepstrum" : (isCepsLpc ? "Ceps-k64" : "Src-k64"),
            nnLabel ? "NN-k64" : "Target"
        };
        ImU32 legendCol[4] = { t.blue, t.emerald, t.cyan, t.violet };
        /* WP-81f / WP-89 / WP-101: keep the pills clickable and their layout
         * stable, but mute the curves that cannot be produced. */
        if (fmode == 0)
            legendCol[2] = ac(t.cyan, 0.35f);
        if (fmode == 0)
            legendCol[3] = ac(t.violet, 0.35f);
        float legendW = 0.0f;
        for (int i = 0; i < 4; ++i)
            legendW += textWidth(legend[i], 9.5f) + 14.0f + 4.0f;
        const float groupW = binsLabelW + binsW + 10.0f + legendW;
        float gx = right - groupW;
        if (gx < pos.x + 12.0f)
            gx = pos.x + 12.0f;

        text(dl, ImVec2(gx, pos.y + 14.0f), t.textMuted, "FFT Bins:", 10.0f,
             monoFont());
        segmented("specBins", ImVec2(gx + binsLabelW, pos.y + 7.0f),
                  ImVec2(binsW, 26.0f), bins, 3, &binsMode_, t.amber);

        float lx = gx + binsLabelW + binsW + 10.0f;
        ImGui::PushID("specLayers");
        auto legendPill = [&](const char* id, const char* label, bool active,
                              ImU32 col) {
            const float pw = textWidth(label, 9.5f) + 14.0f;
            const bool hit = segButton(dl, id, ImVec2(lx, pos.y + 9.0f),
                                       ImVec2(pw, 22.0f), label, active, col);
            lx += pw + 4.0f;
            return hit;
        };
        if (legendPill("##in", legend[0], showIn_, legendCol[0]))
            showIn_ = !showIn_;
        if (legendPill("##out", legend[1], showOut_, legendCol[1]))
            showOut_ = !showOut_;
        if (legendPill("##src", legend[2], showSrcK_, legendCol[2]))
            showSrcK_ = !showSrcK_;
        if (legendPill("##nn", legend[3], showNnK_, legendCol[3]))
            showNnK_ = !showNnK_;
        ImGui::PopID();
    }
    else if (tab_ == TabWaterfall)
    {
        const char* const src[3] = { "Output", "Input 1", "Harm/Perc" };
        const float w = narrow ? 190.0f : 210.0f;
        text(dl, ImVec2(right - w - 62.0f, pos.y + 14.0f), t.textMuted,
             "Source:", 10.0f, monoFont());
        segmented("wfSource", ImVec2(right - w, pos.y + 7.0f), ImVec2(w, 26.0f),
                  src, 3, &wfSource_, t.cyan);
    }
    else
    {
        const char* const hint = narrow ? "PL_UiState · 60 Hz"
                                        : "Atomic PL_UiState · Lock-free";
        const float tw = textWidth(hint, 10.0f, monoFont());
        text(dl, ImVec2(right - tw, pos.y + 14.0f), t.textMuted, hint, 10.0f,
             monoFont());
    }
}

/* ------------------------------------------------------------------ */
/*                          Pitch & Piano                             */
/* ------------------------------------------------------------------ */
void DpfVizStage::drawPitch(DpfVizHost& host, ImVec2 pos, ImVec2 size,
                            const PL_UiState& ui)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const float kbdW = clampf(size.x * 0.085f, 62.0f, 96.0f);
    const float sbW = 9.0f;
    const ImVec2 kbdMin(pos.x, pos.y);
    const ImVec2 kbdMax(kbdMin.x + kbdW, pos.y + size.y);
    const ImVec2 tlMin(kbdMax.x + 8.0f, kbdMin.y);
    const ImVec2 tlMax(pos.x + size.x - (sbW + 6.0f), kbdMax.y);
    const ImVec2 sbMin(tlMax.x + 6.0f, kbdMin.y);
    const ImVec2 sbMax(sbMin.x + sbW, kbdMax.y);

    panel(dl, kbdMin, kbdMax, t.bgInput, t.border, 3.0f, 1.0f);
    panel(dl, tlMin, tlMax, t.bgInput, t.border, 3.0f, 1.0f);

    const float h = kbdMax.y - kbdMin.y;

    /* The note height is fixed, so a taller stage reveals more notes instead
     * of stretching the keyboard. 16 px per white key keeps the density of
     * the two-octave view and grows steplessly: 24 semitones at 230 px,
     * ~36 at 340 px. */
    const int fullLo = 24, fullHi = 108;
    const float kWhiteKeyPx = 16.0f;
    int visibleSemis = static_cast<int>(std::lround(
        (h * 12.0f / 7.0f) / kWhiteKeyPx));
    visibleSemis = std::max(12, std::min(fullHi - fullLo, visibleSemis));
    const int scrollSpan = std::max(1, (fullHi - fullLo) - visibleSemis);

    /* The visible pitch window is scrollable over C1..C8. The wheel and the
     * scrollbar on the right move the window, so the keyboard is not limited
     * to the current C3..C5 view. */
    ImGuiIO& io = ImGui::GetIO();
    /* Paket I.4: never let the wheel inside a modal (Help / Parameter Matrix)
     * or any combo popup scroll the Piano-Roll underneath. */
    if (!ImGui::IsAnyItemActive()
        && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)
        && ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows)
        && ImGui::IsMouseHoveringRect(ImVec2(pos.x, pos.y),
                                      ImVec2(pos.x + size.x, pos.y + size.y)))
    {
        /* Paket I.4b: wheel UP moves toward higher notes; ~4 semitones per
         * notch instead of the old, extremely slow 0.04 of the whole range. */
        if (io.MouseWheel != 0.0f)
        {
            const float step = 4.0f / static_cast<float>(scrollSpan);
            pitchScroll_ = clampf(pitchScroll_ + io.MouseWheel * step,
                                  0.0f, 1.0f);
        }
    }
    int loNote = fullLo + static_cast<int>(std::lround(
        clampf(pitchScroll_, 0.0f, 1.0f) * static_cast<float>(scrollSpan)));
    if (loNote > fullHi - visibleSemis)
        loNote = fullHi - visibleSemis;
    int hiNote = loNote + visibleSemis;

    int whiteNotes[64];
    int nWhite = 0;
    for (int n = loNote; n <= hiNote && nWhite < 64; ++n)
        if (isWhiteKey(n))
            whiteNotes[nWhite++] = n;
    const float whiteH = h / static_cast<float>(nWhite);

    auto activeNote = [&](int note) {
        if (ui.voiced && ui.note == note)
            return true;
        for (int v = 0; v < 16; ++v)
            if (ui.voiceState[v] != 0 && ui.voiceNote[v] == note)
                return true;
        return false;
    };

    /* White keys. */
    for (int i = 0; i < nWhite; ++i)
    {
        const float y1 = kbdMax.y - whiteH * static_cast<float>(i);
        const float y0 = y1 - whiteH;
        const bool act = activeNote(whiteNotes[i]);
        const int pc = ((whiteNotes[i] % 12) + 12) % 12;
        const bool scaleTone = ui.harmonyMask != 0
            && (ui.harmonyMask & (uint16_t)(1u << pc)) != 0;
        ImU32 fill = act ? ac(t.emerald, 0.35f) : IM_COL32(0xE6, 0xED, 0xF3, 0x18);
        if (!act && ui.voiced && ui.note == whiteNotes[i])
            fill = ac(t.cyan, 0.40f);
        else if (!act && scaleTone)
            fill = ac(t.emerald, 0.14f);
        dl->AddRectFilled(ImVec2(kbdMin.x + 1.0f, y0),
                          ImVec2(kbdMax.x - 1.0f, y1), fill, 1.0f);
        dl->AddLine(ImVec2(kbdMin.x, y0), ImVec2(kbdMax.x, y0),
                    ac(t.border, 0.9f), 1.0f);
        /* WP-81a: subtle root dot on the scale highlight (never on an active
         * played or voiced key). */
        if (!act && scaleTone && pc == static_cast<int>(ui.harmonyRoot))
            dl->AddCircleFilled(ImVec2(kbdMax.x - 6.0f, y0 + 5.0f), 2.0f,
                                ac(t.emerald, 0.85f));
        if (whiteNotes[i] % 12 == 0)
        {
            char nm[8];
            noteName(whiteNotes[i], nm, sizeof(nm));
            text(dl, ImVec2(kbdMin.x + 4.0f, y0 + 2.0f), t.textMuted, nm,
                 9.5f, monoFont());
        }
    }

    /* Black keys. */
    for (int i = 0; i < nWhite; ++i)
    {
        const int note = whiteNotes[i];
        const int upper = note + 1;
        if (upper > hiNote || isWhiteKey(upper))
            continue;
        const float boundaryY = kbdMax.y - whiteH * static_cast<float>(i + 1);
        const float bh = whiteH * 0.62f;
        const float bw = (kbdMax.x - kbdMin.x) * 0.62f;
        const bool act = activeNote(upper);
        const int pc = ((upper % 12) + 12) % 12;
        const bool scaleTone = ui.harmonyMask != 0
            && (ui.harmonyMask & (uint16_t)(1u << pc)) != 0;
        ImU32 fill = act ? ac(t.emerald, 0.55f) : IM_COL32(0x0D, 0x11, 0x17, 0xFF);
        if (!act && ui.voiced && ui.note == upper)
            fill = ac(t.cyan, 0.62f);
        else if (!act && scaleTone)
            fill = ac(t.emerald, 0.18f);
        dl->AddRectFilled(ImVec2(kbdMin.x + 1.0f, boundaryY - bh * 0.5f),
                          ImVec2(kbdMin.x + bw, boundaryY + bh * 0.5f),
                          fill, 2.0f);
        dl->AddRect(ImVec2(kbdMin.x + 1.0f, boundaryY - bh * 0.5f),
                    ImVec2(kbdMin.x + bw, boundaryY + bh * 0.5f),
                    t.border, 2.0f, 0, 1.0f);
    }

    /* Interactive keyboard: click/hold auditions a note. */
    ImGui::PushID("pianoKeys");
    ImGui::SetCursorScreenPos(kbdMin);
    ImGui::InvisibleButton("##keys", ImVec2(kbdW, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();
    ImGui::PopID();

    int clickedNote = -1;
    if (held || (hovered && ImGui::IsMouseDown(ImGuiMouseButton_Left)))
    {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        int wi = static_cast<int>((kbdMax.y - mp.y) / whiteH);
        wi = std::max(0, std::min(nWhite - 1, wi));
        clickedNote = whiteNotes[wi];
        const float boundaryY = kbdMax.y - whiteH * static_cast<float>(wi + 1);
        const int upper = whiteNotes[wi] + 1;
        if (upper <= hiNote && !isWhiteKey(upper)
            && mp.x < kbdMin.x + (kbdMax.x - kbdMin.x) * 0.62f
            && std::fabs(mp.y - boundaryY) < whiteH * 0.32f)
            clickedNote = upper;
    }

    if (held && clickedNote >= 0 && clickedNote != previewHeldNote_)
    {
        if (previewHeldNote_ >= 0)
            host.vizPreviewNote(previewHeldNote_, false);
        previewHeldNote_ = clickedNote;
        host.vizPreviewNote(clickedNote, true);
    }
    if (!held && previewHeldNote_ >= 0)
    {
        host.vizPreviewNote(previewHeldNote_, false);
        previewHeldNote_ = -1;
    }

    /* Timeline. */
    const float trx = tlMin.x + 30.0f;
    const float trw = (tlMax.x - 10.0f) - trx;
    const Rect trr { trx, tlMin.y + 6.0f, trw,
                     (tlMax.y - 8.0f) - (tlMin.y + 6.0f) };

    /* WP-81a/WP-81b: compact harmony/chord badge top-left of the timeline. */
    {
        const int pitchMode = static_cast<int>(
            host.vizParam(PL_PARAM_PITCH_SOURCE) + 0.5f);
        const int voicingIdx = static_cast<int>(
            host.vizParam(PL_PARAM_HARMONY_VOICING) + 0.5f);
        const char* voicingName = pl_params_choice_label(
            PL_PARAM_HARMONY_VOICING, voicingIdx);
        /* WP-100: kompakter Unison-Tag fuer die Harmony-/Poly-Badges. */
        const int uMode = static_cast<int>(
            host.vizParam(PL_PARAM_VOICE_UNISON) + 0.5f);
        char uTag[12];
        uTag[0] = '\0';
        if (uMode > 0)
            std::snprintf(uTag, sizeof(uTag), (uMode == PL_UNISON_FILL)
                              ? " · Fill" : " · %dx", uMode + 1);

        if (pitchMode == 5)
        {
            PL_ChordInfo ci {};
            char sym[32] = {};
            char chordBadge[128];
            ci.valid = ui.harmonyMask != 0 && ui.chordRootPc >= 0
                       && ui.chordRootPc <= 11;
            ci.held = ui.chordHeld;
            ci.rootPc = ui.chordRootPc;
            ci.bassPc = ui.chordBassPc;
            ci.quality = static_cast<PL_ChordQuality>(ui.chordQuality);
            ci.pcMask = ui.harmonyMask;
            if (ci.valid)
            {
                pl_chord_format_name(&ci, sym, sizeof(sym));
                std::snprintf(chordBadge, sizeof(chordBadge), "%s · %s%s%s",
                              sym,
                              (voicingName != nullptr) ? voicingName : "?",
                              ci.held ? " · HOLD" : "", uTag);
                badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f), chordBadge,
                      ci.held ? t.amber : t.emerald,
                      ac(ci.held ? t.amber : t.emerald, 0.14f),
                      ac(ci.held ? t.amber : t.emerald, 0.55f), 19.0f);
            }
            else
            {
                badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f),
                      "MIDI Chord · Play chord...", t.textMuted,
                      ac(t.textMuted, 0.10f), ac(t.textMuted, 0.45f), 19.0f);
            }
        }
        else if (pitchMode == PL_SRC_FIXED_STACK)
        {
            /* WP-99: Fixed Stack badge - voice count from the same Fill/
             * min(Slots, Max Voices) rule as the audio path. */
            int nAct = 0;
            bool allZero = true;
            int maxV = static_cast<int>(std::lround(
                static_cast<double>(host.vizParam(PL_PARAM_MAX_VOICES))));
            const bool fill = host.vizParam(PL_PARAM_STACK_FILL) > 0.5f;
            char stackBadge[64];
            if (maxV < 1) maxV = 1;
            if (maxV > PL_MAX_VOICES) maxV = PL_MAX_VOICES;
            for (int i = 0; i < PL_STACK_MAX_SLOTS; ++i)
            {
                const int st = static_cast<int>(std::lround(
                    static_cast<double>(
                        host.vizParam(PL_PARAM_STACK_SLOT_1 + i))));
                if (st <= PL_STACK_SLOT_OFF)
                    continue;
                ++nAct;
                if (st != 0)
                    allZero = false;
            }
            {
                const int nOut = (nAct == 0) ? 0
                    : (fill ? maxV : std::min(nAct, maxV));
                std::snprintf(stackBadge, sizeof(stackBadge),
                              (nAct > 0 && allZero)
                                  ? "Fixed Stack · Unison (%dv)"
                                  : "Fixed Stack · %dv",
                              nOut);
            }
            badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f), stackBadge,
                  (nAct > 0) ? t.emerald : t.textMuted,
                  ac((nAct > 0) ? t.emerald : t.textMuted, 0.14f),
                  ac((nAct > 0) ? t.emerald : t.textMuted, 0.55f), 19.0f);
        }
        else if (uMode > 0 && (pitchMode == 2 || pitchMode == 3))
        {
            /* WP-100: MIDI Mono/Poly mit aktivem Unison/ Voice Fill. */
            char uniBadge[48];
            if (uMode == PL_UNISON_FILL)
                std::snprintf(uniBadge, sizeof(uniBadge), "%s · Voice Fill",
                              (pitchMode == 2) ? "MIDI Mono" : "MIDI Poly");
            else
                std::snprintf(uniBadge, sizeof(uniBadge), "%s · Unison %dx",
                              (pitchMode == 2) ? "MIDI Mono" : "MIDI Poly",
                              uMode + 1);
            badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f), uniBadge, t.emerald,
                  ac(t.emerald, 0.14f), ac(t.emerald, 0.55f), 19.0f);
        }
        else if (ui.harmonyMask != 0)
        {
            const int keyIdx = static_cast<int>(
                host.vizParam(PL_PARAM_HARMONY_KEY) + 0.5f);
            const int scaleIdx = static_cast<int>(
                host.vizParam(PL_PARAM_HARMONY_SCALE) + 0.5f);
            const char* keyName = pl_params_choice_label(PL_PARAM_HARMONY_KEY,
                                                         keyIdx);
            const char* scaleName = pl_params_choice_label(
                PL_PARAM_HARMONY_SCALE, scaleIdx);
            char scaleBadge[112];
            std::snprintf(scaleBadge, sizeof(scaleBadge), "%s %s · %s%s",
                          (keyName != nullptr) ? keyName : "?",
                          (scaleName != nullptr) ? scaleName : "?",
                          (voicingName != nullptr) ? voicingName : "?", uTag);
            badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f), scaleBadge, t.emerald,
                  ac(t.emerald, 0.14f), ac(t.emerald, 0.55f), 19.0f);
        }
    }

    int firstC = ((loNote + 11) / 12) * 12;
    for (int note = firstC; note <= hiNote; note += 12)
    {
        const float y = static_cast<float>(noteToY(note, trr, loNote, hiNote));
        dl->AddLine(ImVec2(trr.x, y), ImVec2(trr.x + trr.w, y),
                    ac(t.border, 0.55f), 1.0f);
        char nm[8];
        noteName(note, nm, sizeof(nm));
        text(dl, ImVec2(tlMin.x + 4.0f, y - 6.0f), t.textMuted, nm, 9.0f,
             monoFont());
    }

    const double a4 = host.vizParam(PL_PARAM_A4);
    const int n = std::min(histCount_, 360);
    const float xStep = trr.w / 359.0f;

    auto histAt = [&](int ageFromNewest) -> const PitchSample& {
        int idx = (histWrite_ - 1 - ageFromNewest + kHistoryCapacity * 2)
                % kHistoryCapacity;
        return hist_[idx];
    };

    /* Unclamped on purpose: a trace that leaves the visible pitch window is
     * cut by the clip rect below instead of being flattened onto the border. */
    auto midiY = [&](double hz) {
        const double m = hzToMidi(hz, a4 > 0.0 ? a4 : 440.0);
        const float tt = static_cast<float>(
            (m - static_cast<double>(loNote))
            / static_cast<double>(std::max(1, hiNote - loNote)));
        return trr.y + (1.0f - tt) * trr.h;
    };

    const float traceTop = trr.y;
    const float traceBottom = trr.y + trr.h;
    dl->PushClipRect(ImVec2(trr.x, trr.y),
                     ImVec2(trr.x + trr.w, trr.y + trr.h), true);

    /* Numeric fractional-MIDI -> Y mapping (for the continuous voice lines). */
    auto midiValY = [&](float m) {
        const float tt = (m - static_cast<float>(loNote))
                       / static_cast<float>(std::max(1, hiNote - loNote));
        return trr.y + (1.0f - tt) * trr.h;
    };

    /* WP-91: Pitch Min/Max recognition bounds. Drawn first so every live
     * curve sits on top; regions outside the detector window are softly
     * dimmed. Only a hint, never an input target. */
    {
        const PitchBounds pb = computePitchBounds(
            host.vizParam(PL_PARAM_PITCH_MIN_HZ),
            host.vizParam(PL_PARAM_PITCH_MAX_HZ),
            static_cast<float>(a4 > 0.0 ? a4 : 440.0));
        const float yHi = midiValY(pb.maxMidi);   /* higher pitch -> smaller y */
        const float yLo = midiValY(pb.minMidi);
        const ImU32 dimCol = IM_COL32(0x00, 0x00, 0x00, 0x3A);
        if (yHi > traceTop)
        {
            const float y1 = std::min(yHi, traceBottom);
            if (y1 > traceTop)
                dl->AddRectFilled(ImVec2(trr.x, traceTop),
                                  ImVec2(trr.x + trr.w, y1), dimCol);
        }
        if (yLo < traceBottom)
        {
            const float y0 = std::max(yLo, traceTop);
            if (y0 < traceBottom)
                dl->AddRectFilled(ImVec2(trr.x, y0),
                                  ImVec2(trr.x + trr.w, traceBottom), dimCol);
        }
        auto boundary = [&](float y, const char* label, float dy) {
            if (y < traceTop || y > traceBottom)
                return;
            for (float x = trr.x; x < trr.x + trr.w; x += 14.0f)
                dl->AddLine(ImVec2(x, y),
                            ImVec2(std::min(x + 6.0f, trr.x + trr.w), y),
                            ac(t.textMuted, 0.50f), 1.0f);
            textRight(dl, ImVec2(trr.x + trr.w - 6.0f, y + dy),
                      t.textSecond, label, 9.0f, monoFont());
        };
        char loLabel[32], hiLabel[32];
        std::snprintf(loLabel, sizeof(loLabel), "Min %.0f Hz", pb.minHz);
        std::snprintf(hiLabel, sizeof(hiLabel), "Max %.0f Hz", pb.maxHz);
        boundary(yHi, hiLabel, -11.0f);   /* Max label above the line */
        boundary(yLo, loLabel, 3.0f);     /* Min label below the line */
    }

    /* Raw played MIDI keys as subtle amber steps (behind the live curves). */
    if (showPitchMidi_)
    {
        for (int k = 1; k < n; ++k)
        {
            const PitchSample& a = histAt(k);
            const PitchSample& b = histAt(k - 1);
            const float x0 = trr.x + trr.w - static_cast<float>(k) * xStep;
            const float x1 = x0 + xStep;
            for (int v = 0; v < 16; ++v)
            {
                if (a.midiNote[v] < 0 || b.midiNote[v] < 0)
                    continue;
                const float y = midiValY(static_cast<float>(a.midiNote[v]));
                if (y < traceTop - 2.0f || y > traceBottom + 2.0f)
                    continue;
                dl->AddLine(ImVec2(x0, y), ImVec2(x1, y), ac(t.amber, 0.45f),
                            1.3f);
            }
        }
    }

    /* In 2 trace (blue reference). */
    if (showPitchIn2_)
    {
        for (int k = 1; k < n; ++k)
        {
            const PitchSample& a = histAt(k);
            const PitchSample& b = histAt(k - 1);
            if (!a.refActive || !b.refActive || a.refF0 <= 0.0f || b.refF0 <= 0.0f)
                continue;
            const float y0 = midiY(a.refF0);
            const float y1 = midiY(b.refF0);
            /* Only skip when the whole segment is outside; otherwise the clip
             * rect cuts it exactly at the border crossing. */
            if ((y0 < traceTop - 2.0f && y1 < traceTop - 2.0f)
                || (y0 > traceBottom + 2.0f && y1 > traceBottom + 2.0f))
                continue;
            const float x0 = trr.x + trr.w - static_cast<float>(k) * xStep;
            const float x1 = x0 + xStep;
            dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), ac(t.blue, 0.85f), 1.6f);
        }
    }

    /* In 1 input f0 trace (cyan, brightness by confidence). */
    if (showPitchIn1_)
    {
        for (int k = 1; k < n; ++k)
        {
            const PitchSample& a = histAt(k);
            const PitchSample& b = histAt(k - 1);
            if (!a.voiced || !b.voiced || a.inF0 <= 0.0f || b.inF0 <= 0.0f)
                continue;
            const float y0 = midiY(a.inF0);
            const float y1 = midiY(b.inF0);
            if ((y0 < traceTop - 2.0f && y1 < traceTop - 2.0f)
                || (y0 > traceBottom + 2.0f && y1 > traceBottom + 2.0f))
                continue;
            const float conf = clampf(0.5f * (a.confidence + b.confidence), 0.0f, 1.0f);
            const float x0 = trr.x + trr.w - static_cast<float>(k) * xStep;
            const float x1 = x0 + xStep;
            dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1),
                        ac(t.cyan, 0.30f + 0.70f * conf), 2.2f);
        }
    }

    /* Live per-voice continuous output lines (Emerald/Mint/Teal family). */
    if (showPitchVoices_)
    {
        const ImU32 voicePal[6] = {
            t.emerald,
            mix(t.emerald, t.cyan, 0.40f),
            mix(t.emerald, t.blue, 0.30f),
            mix(t.emerald, IM_COL32(0xFB, 0xF0, 0x9B, 0xFF), 0.35f),
            mix(t.emerald, IM_COL32(0xA3, 0xE6, 0x35, 0xFF), 0.45f),
            mix(t.cyan, t.emerald, 0.55f)
        };
        for (int v = 0; v < 16; ++v)
        {
            const ImU32 col = ac(voicePal[v % 6], 0.92f);
            for (int k = 1; k < n; ++k)
            {
                const PitchSample& a = histAt(k);
                const PitchSample& b = histAt(k - 1);
                if (a.voiceOutMidi[v] < 0.0f || b.voiceOutMidi[v] < 0.0f)
                    continue;
                const float y0 = midiValY(a.voiceOutMidi[v]);
                const float y1 = midiValY(b.voiceOutMidi[v]);
                if ((y0 < traceTop - 2.0f && y1 < traceTop - 2.0f)
                    || (y0 > traceBottom + 2.0f && y1 > traceBottom + 2.0f))
                    continue;
                const float x0 = trr.x + trr.w - static_cast<float>(k) * xStep;
                const float x1 = x0 + xStep;
                dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), col, 1.8f);
            }
        }
    }

    /* Beatbox hit marker (amber ticks at the bottom). */
    for (int k = 0; k < n; ++k)
    {
        const PitchSample& s = histAt(k);
        if (!s.percHit)
            continue;
        const float x = trr.x + trr.w - static_cast<float>(k) * xStep;
        dl->AddLine(ImVec2(x, trr.y + trr.h - 10.0f),
                    ImVec2(x, trr.y + trr.h), ac(t.amber, 0.75f), 1.5f);
    }

    dl->PopClipRect();

    /* Paket I.4b: 1:1 drag-to-scroll directly on the Piano-Roll timeline.
     * The keyboard (kbdMin..kbdMax) stays reserved for note auditioning and
     * the scrollbar (sbMin..sbMax) remains the direct grab handle. */
    ImGui::PushID("pitchTimelineDrag");
    ImGui::SetCursorScreenPos(tlMin);
    ImGui::InvisibleButton("##drag", ImVec2(tlMax.x - tlMin.x, h));
    if (ImGui::IsItemHovered() || ImGui::IsItemActive())
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    if (ImGui::IsItemActivated())
    {
        pitchDragStartY_ = io.MousePos.y;
        pitchDragStartScroll_ = pitchScroll_;
    }
    if (ImGui::IsItemActive())
    {
        const float dy = io.MousePos.y - pitchDragStartY_;
        const float pxPerSemi =
            std::max(1.0f, trr.h / static_cast<float>(visibleSemis));
        const float dSemis = dy / pxPerSemi;
        /* Touch-scroll: dragging DOWN pulls the pitch roll down, revealing
         * HIGHER notes. */
        pitchScroll_ = clampf(pitchDragStartScroll_
                              + dSemis / static_cast<float>(scrollSpan),
                              0.0f, 1.0f);
    }
    ImGui::PopID();

    /* Vertical scrollbar for the visible C1..C8 pitch window. */
    {
        const float trackH = h;
        const float thumbH = std::max(24.0f,
            trackH * static_cast<float>(visibleSemis)
            / static_cast<float>(fullHi - fullLo));
        /* Paket I.4b: thumb at the TOP for high notes (pitchScroll_ == 1),
         * at the BOTTOM for low notes (pitchScroll_ == 0). */
        const float thumbY = sbMin.y
            + (trackH - thumbH) * (1.0f - clampf(pitchScroll_, 0.0f, 1.0f));
        panel(dl, sbMin, sbMax, t.bgInput, t.border, 3.0f, 1.0f);
        dl->AddRectFilled(ImVec2(sbMin.x + 2.0f, thumbY),
                          ImVec2(sbMax.x - 2.0f, thumbY + thumbH),
                          t.borderStrong, 3.0f);

        ImGui::PushID("pitchScrollbar");
        ImGui::SetCursorScreenPos(sbMin);
        ImGui::InvisibleButton("##track", ImVec2(sbW, trackH));
        if (ImGui::IsItemActive())
        {
            const float rel = (io.MousePos.y - sbMin.y - thumbH * 0.5f)
                            / std::max(1.0f, trackH - thumbH);
            pitchScroll_ = clampf(1.0f - rel, 0.0f, 1.0f);
        }
        ImGui::PopID();
    }

}

/* ------------------------------------------------------------------ */
/*                       Spectrum & Formant                           */
/* ------------------------------------------------------------------ */
void DpfVizStage::drawSpectrum(DpfVizHost& host, ImVec2 pos, ImVec2 size,
                               const PL_UiState& ui)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const double sr = std::max(8000.0, host.vizSampleRate());

    computeSpectra(host, ui);
    const int motor = static_cast<int>(
        host.vizParam(PL_PARAM_ENGINE_MOTOR) + 0.5f);

    const Rect r { pos.x + 42.0f, pos.y + 14.0f, size.x - 42.0f - 18.0f,
                   size.y - 14.0f - 40.0f };
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgInput,
          t.border, 3.0f, 1.0f);

    /* dB grid. */
    for (int db = 0; db >= -90; db -= 18)
    {
        const float y = dbToY(static_cast<float>(db), r);
        dl->AddLine(ImVec2(r.x, y), ImVec2(r.x + r.w, y), ac(t.border, 0.45f), 1.0f);
        char txt[12];
        std::snprintf(txt, sizeof(txt), "%d", db);
        textRight(dl, ImVec2(r.x - 8.0f, y - 5.0f), t.textMuted, txt, 9.0f,
                  monoFont());
    }
    for (int f = 100; f <= 16000; f *= 2)
    {
        const float x = freqToX(static_cast<float>(f), r);
        dl->AddLine(ImVec2(x, r.y), ImVec2(x, r.y + r.h), ac(t.border, 0.35f), 1.0f);
    }

    /* Bin grid (optional). */
    {
        const int fftChoice = static_cast<int>(host.vizParam(PL_PARAM_FFT_SIZE) + 0.5f);
        int nfft = 1024 << (fftChoice < 0 ? 0 : (fftChoice > 3 ? 3 : fftChoice));
        if (nfft < 256) nfft = 256;
        if (binsMode_ == 2)
        {
            const int maxBin = std::min(1024, static_cast<int>(2000.0f
                           * static_cast<float>(nfft) / static_cast<float>(sr)));
            for (int b = 1; b <= maxBin; ++b)
            {
                const float x = freqToX(static_cast<float>(b) * static_cast<float>(sr)
                                        / static_cast<float>(nfft), r);
                if (x > r.x + 1.0f && x < r.x + r.w - 1.0f)
                    dl->AddLine(ImVec2(x, r.y), ImVec2(x, r.y + r.h),
                                ac(t.cyan, 0.06f), 1.0f);
            }
        }

        int nActive = nfft;
        if (motor == 4)
        {
            const int sc = static_cast<int>(host.vizParam(PL_PARAM_MULTIRES_SHORT_FFT) + 0.5f);
            if (sc == 0)
                nActive = (sr > 50000.0) ? 2048 : 1024;
            else
                nActive = 512 << (sc - 1);
            if (nActive >= nfft)
                nActive = nfft / 2;
        }
        const float lobeHz = 4.0f * static_cast<float>(sr)
                           / static_cast<float>(std::max(64, nActive));
        if (ui.voiced && ui.f0 > 0.0f && ui.f0 < lobeHz && binsMode_ != 0)
        {
            const float x = freqToX(lobeHz, r);
            if (x <= r.x + r.w)
            {
                dl->AddLine(ImVec2(x, r.y), ImVec2(x, r.y + r.h),
                            ac(t.amber, 0.65f), 1.5f);
                char warn[96];
                std::snprintf(warn, sizeof(warn),
                              "Harmonic/bin overlap: f0 %.0f Hz < Main-Lobe %.0f Hz",
                              ui.f0, lobeHz);
                badge(dl, ImVec2(r.x + 8.0f, r.y + 8.0f), warn, t.amber,
                      ac(t.amber, 0.16f), ac(t.amber, 0.55f), 18.0f);
            }
        }
    }

    /* WP-91: Pitch Min/Max recognition bounds on the log-f axis. Drawn
     * behind the spectrum/formant curves and the Multi-Res handle. Adds no
     * ImGui item, so it can never capture mouse input or the split drag. */
    {
        const PitchBounds pb = computePitchBounds(
            host.vizParam(PL_PARAM_PITCH_MIN_HZ),
            host.vizParam(PL_PARAM_PITCH_MAX_HZ),
            host.vizParam(PL_PARAM_A4));
        const float xLo = r.x + pb.minFrac * r.w;
        const float xHi = r.x + pb.maxFrac * r.w;
        const ImU32 dimCol = IM_COL32(0x00, 0x00, 0x00, 0x3A);
        if (xLo > r.x + 0.5f)
            dl->AddRectFilled(ImVec2(r.x, r.y), ImVec2(xLo, r.y + r.h), dimCol);
        if (xHi < r.x + r.w - 0.5f)
            dl->AddRectFilled(ImVec2(xHi, r.y), ImVec2(r.x + r.w, r.y + r.h),
                              dimCol);
        auto vBoundary = [&](float x, const char* label, float dx) {
            if (x < r.x || x > r.x + r.w)
                return;
            for (float y = r.y; y < r.y + r.h; y += 14.0f)
                dl->AddLine(ImVec2(x, y),
                            ImVec2(x, std::min(y + 6.0f, r.y + r.h)),
                            ac(t.textMuted, 0.50f), 1.0f);
            text(dl, ImVec2(x + dx, r.y + 4.0f), t.textSecond, label, 9.0f,
                 monoFont());
        };
        vBoundary(xLo, "Min", 3.0f);
        vBoundary(xHi, "Max", -textWidth("Max", 9.0f, monoFont()) - 3.0f);
    }

    if (haveSpectrum_)
    {
        if (showIn_)
            drawSpectrumCurve(dl, specInSm_, specCurveBin0_, specCurveBin1_,
                              specCurveFrac_, r, ac(t.cyan, 0.85f), 1.5f, true);
        if (showOut_)
            drawSpectrumCurve(dl, specOutSm_, specCurveBin0_, specCurveBin1_,
                              specCurveFrac_, r, ac(t.emerald, 0.95f), 1.8f,
                              false);

        /* Formant envelopes: same cached curve helper, already calibrated
         * against the input spectrum and smoothed in computeSpectra(). */
        const int fmode = static_cast<int>(
            host.vizParam(PL_PARAM_FORMANT_MODE) + 0.5f);
        if (fmode != 0 && (showSrcK_ || showNnK_))
        {
            /* WP-81g: once an envelope has decayed to the floor it is not
             * drawn at all, so silence shows no flat ghost line. */
            if (showSrcK_ && envelopeVisible(envSrcSm_))
                drawSpectrumCurve(dl, envSrcSm_, specCurveBin0_,
                                  specCurveBin1_, specCurveFrac_, r,
                                  ac(t.textSecond, 0.85f), 1.3f, false);
            if (showNnK_ && targetSmInit_ && envelopeVisible(envTargetSm_))
            {
                /* WP-101: translucent Multi-Voice Formant Corridor behind the
                 * crisp violet Target curve. */
                if (bandSmActive_ && envelopeVisible(envBandHiSm_))
                    drawSpectrumBand(dl, envBandLoSm_, envBandHiSm_,
                                     specCurveBin0_, specCurveBin1_,
                                     specCurveFrac_, r, t.violet);
                drawSpectrumCurve(dl, envTargetSm_, specCurveBin0_,
                                  specCurveBin1_, specCurveFrac_, r,
                                  ac(t.violet, 0.95f), 1.6f, false);
            }
        }
    }

    /* Draggable Multi-Res split line. WP-89: ImGui::InvisibleButton never
     * calls MarkItemEdited(), so IsItemDeactivatedAfterEdit() can never fire.
     * The drag therefore ends on release (item inactive / mouse up), and every
     * exit path releases the host edit gesture exactly once. */
    if (motor == 4)
    {
        const float split = host.vizParam(PL_PARAM_MULTIRES_SPLIT_HZ);
        const float x = freqToX(split, r);
        const float bx0 = freqToX(split * 0.96f, r);
        const float bx1 = freqToX(split * 1.04f, r);
        dl->AddRectFilled(ImVec2(bx0, r.y), ImVec2(bx1, r.y + r.h),
                          ac(t.cyan, 0.07f));
        dl->AddLine(ImVec2(x, r.y), ImVec2(x, r.y + r.h), ac(t.cyan, 0.95f), 1.6f);
        dl->AddTriangleFilled(ImVec2(x, r.y), ImVec2(x - 5.0f, r.y - 7.0f),
                              ImVec2(x + 5.0f, r.y - 7.0f), t.cyan);

        ImGui::PushID("splitLine");
        ImGui::SetCursorScreenPos(ImVec2(x - 8.0f, r.y));
        ImGui::InvisibleButton("##split", ImVec2(16.0f, r.h));
        const bool hovered   = ImGui::IsItemHovered();
        const bool active    = ImGui::IsItemActive();
        const bool mouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
        if (hovered || active || splitDragging_)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (ImGui::IsItemActivated() && !splitDragging_)
        {
            splitDragging_ = true;
            host.vizBeginEdit(PL_PARAM_MULTIRES_SPLIT_HZ);
        }
        if (splitDragging_)
        {
            if (!active || !mouseDown || ImGui::IsItemDeactivated())
            {
                cancelSplitDrag(host);
            }
            else
            {
                const float mx = ImGui::GetIO().MousePos.x;
                const float hz = xToFreq(mx, r);
                host.vizSetParam(PL_PARAM_MULTIRES_SPLIT_HZ,
                                 clampf(hz, 400.0f, 4000.0f));
            }
        }
        ImGui::PopID();

        char txt[64];
        std::snprintf(txt, sizeof(txt), "Split %.0f Hz (drag)", split);
        badge(dl, ImVec2(x + 8.0f, r.y + r.h - 22.0f), txt, t.cyan,
              ac(t.cyan, 0.14f), ac(t.cyan, 0.55f), 17.0f);
    }
    else
    {
        cancelSplitDrag(host);
    }

    /* Bottom axis + HUD. */
    const float yBase = r.y + r.h + 6.0f;
    static const float marks[7] = { 50, 100, 500, 1000, 5000, 10000, 16000 };
    static const char* const markTxt[7] =
        { "50", "100", "500", "1k", "5k", "10k", "16k" };
    for (int i = 0; i < 7; ++i)
    {
        if (marks[i] < kFMin || marks[i] > kFMax)
            continue;
        const float x = freqToX(marks[i], r);
        dl->AddLine(ImVec2(x, r.y + r.h), ImVec2(x, r.y + r.h + 3.0f),
                    t.borderStrong, 1.0f);
        const float tw = textWidth(markTxt[i], 9.0f, monoFont());
        float lx = x - tw * 0.5f;
        lx = std::min(lx, pos.x + size.x - 6.0f - tw);
        lx = std::max(lx, pos.x + 2.0f);
        text(dl, ImVec2(lx, yBase), t.textMuted, markTxt[i], 9.0f, monoFont());
    }

    char hud[160];
    const int fftChoice = static_cast<int>(host.vizParam(PL_PARAM_FFT_SIZE) + 0.5f);
    const int nfft = 1024 << (fftChoice < 0 ? 0 : (fftChoice > 3 ? 3 : fftChoice));
    const char* motorName = pl_params_choice_label(PL_PARAM_ENGINE_MOTOR, motor);
    if (motorName == nullptr) motorName = "?";
    if (motor == 4)
    {
        const int sc = static_cast<int>(host.vizParam(PL_PARAM_MULTIRES_SHORT_FFT) + 0.5f);
        int nShort = (sc == 0) ? ((sr > 50000.0) ? 2048 : 1024) : (512 << (sc - 1));
        std::snprintf(hud, sizeof(hud), "%s · N=%d/%d · Split %.0f Hz · Analyzer %d",
                      motorName, nfft, nShort,
                      host.vizParam(PL_PARAM_MULTIRES_SPLIT_HZ), kFftSize);
    }
    else if (motor == 0)
        std::snprintf(hud, sizeof(hud), "%s · Engine N=%d · Analyzer %d · Hann",
                      motorName, nfft, kFftSize);
    else if (motor == 2)
        std::snprintf(hud, sizeof(hud), "%s · Window %.0f ms · Analyzer %d",
                      motorName, host.vizParam(PL_PARAM_PSYNC_WINDOW_MS), kFftSize);
    else
        std::snprintf(hud, sizeof(hud), "%s · Time-domain · Analyzer %d",
                      motorName, kFftSize);
    text(dl, ImVec2(r.x, pos.y + size.y - 17.0f), t.textMuted, hud, 10.0f,
         monoFont());
}

/* ------------------------------------------------------------------ */
/*                            Waterfall                               */
/* ------------------------------------------------------------------ */
void DpfVizStage::drawWaterfall(DpfVizHost& host, ImVec2 pos, ImVec2 size,
                                const PL_UiState& ui)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    (void)ui;

    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgInput,
          t.border, 3.0f, 1.0f);
    const Rect r { pos.x + 46.0f, pos.y + 12.0f, size.x - 58.0f,
                   size.y - 28.0f };

    ensureFft();
    if (rfft_ == nullptr)
    {
        text(dl, ImVec2(r.x, r.y + 12.0f), t.rose, "FFT unavailable", 12.0f);
        return;
    }

    /* One new column per 33 ms and only when new audio arrived: halves the
     * FFT + glTexSubImage2D work and stops scrolling when audio stops. */
    {
        const DpfTelemetryBridge* tel = host.vizTelemetry();
        const uint32_t wp = (tel != nullptr) ? tel->writePosition() : 0u;
        const double now = stageNow();
        if (wp != lastWfWritePos_ && now - lastWfColumnTime_ >= (1.0 / 30.0))
        {
            uploadWaterfallColumn(host, wfSource_);
            lastWfWritePos_ = wp;
            lastWfColumnTime_ = now;
        }
        else if (wp == lastWfWritePos_ && texWrite_ == 0)
        {
            uploadWaterfallColumn(host, wfSource_);
            lastWfWritePos_ = wp;
            lastWfColumnTime_ = now;
        }
    }

    if (tex_ != 0)
    {
        const float frac = static_cast<float>(texWrite_) / static_cast<float>(kWfW);
        const float splitX = r.x + (1.0f - frac) * r.w;
        const ImTextureID tex = (ImTextureID)(intptr_t)tex_;
        if (frac < 0.999f)
        {
            dl->AddImage(tex, ImVec2(r.x, r.y), ImVec2(splitX, r.y + r.h),
                         ImVec2(frac, 0.0f), ImVec2(1.0f, 1.0f));
        }
        if (frac > 0.001f)
        {
            dl->AddImage(tex, ImVec2(splitX, r.y), ImVec2(r.x + r.w, r.y + r.h),
                         ImVec2(0.0f, 0.0f), ImVec2(frac, 1.0f));
        }
    }
    else
    {
        text(dl, ImVec2(r.x, r.y + 12.0f), t.rose,
             "GL texture unavailable", 12.0f);
    }

    /* Frequency grid overlay. */
    for (int f = 50; f <= 16000; f *= 2)
    {
        const float tt = std::log(static_cast<float>(f) / kFMin)
                       / std::log(kFMax / kFMin);
        const float y = r.y + r.h * (1.0f - tt);
        dl->AddLine(ImVec2(r.x, y), ImVec2(r.x + r.w, y), ac(t.border, 0.40f), 1.0f);
        char txt[12];
        if (f >= 1000)
            std::snprintf(txt, sizeof(txt), "%dk", f / 1000);
        else
            std::snprintf(txt, sizeof(txt), "%d", f);
        textRight(dl, ImVec2(r.x - 8.0f, y - 5.0f), t.textMuted, txt, 9.0f,
                  monoFont());
    }

    /* Colormap legend, inset 12 px from the right and 8 px from the bottom. */
    const float lx = pos.x + size.x - 12.0f - 80.0f;
    const float ly = pos.y + size.y - 8.0f - 6.0f;
    for (int i = 0; i < 100; ++i)
    {
        const ImU32 c = waterfallColor(static_cast<float>(i) / 99.0f);
        dl->AddRectFilled(ImVec2(lx + i * 0.8f, ly),
                          ImVec2(lx + (i + 1) * 0.8f, ly + 6.0f), c);
    }
    text(dl, ImVec2(lx - 28.0f, ly - 4.0f), t.textMuted, "-90", 9.0f, monoFont());
    textRight(dl, ImVec2(lx + 80.0f, ly - 4.0f), t.textMuted, "0 dB", 9.0f,
              monoFont());
}

/* ------------------------------------------------------------------ */
/*                            Engine X-Ray                            */
/* ------------------------------------------------------------------ */
void DpfVizStage::drawXray(DpfVizHost& host, ImVec2 pos, ImVec2 size,
                           const PL_UiState& ui)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    /* The 40-band live view reuses the input spectrum; compute it here when
     * the user is on the X-Ray tab instead of the spectrum tab. */
    computeSpectra(host, ui);

    const float gap = 6.0f;
    const float w1 = size.x * 0.40f;
    const float w2 = size.x * 0.30f - gap;
    const float w3 = size.x - w1 - w2 - gap * 2.0f;
    ImVec2 c1(pos.x, pos.y);
    ImVec2 c2(pos.x + w1 + gap, pos.y);
    ImVec2 c3(pos.x + w1 + w2 + gap * 2.0f, pos.y);
    const ImVec2 sh(size.x, size.y);

    /* --- Voice pool. --- */
    panel(dl, c1, ImVec2(c1.x + w1, c1.y + sh.y), t.bgPanel, t.border, 3.0f, 1.0f);
    text(dl, ImVec2(c1.x + 12.0f, c1.y + 8.0f), t.text, "Voice Pool (16 Slots)",
         11.0f);
    {
        char sum[48];
        std::snprintf(sum, sizeof(sum), "%d / %d active", ui.activeVoices,
                      static_cast<int>(host.vizParam(PL_PARAM_MAX_VOICES) + 0.5f));
        textRight(dl, ImVec2(c1.x + w1 - 12.0f, c1.y + 8.0f), t.emerald, sum, 10.5f,
                  monoFont());
    }
    {
        const float gx = c1.x + 12.0f;
        const float gy = c1.y + 30.0f;
        const float cw = (w1 - 24.0f - 3.0f * 4.0f) / 4.0f;
        const float ch = (sh.y - 42.0f - 12.0f - 3.0f * 4.0f) / 4.0f;
        int minNote = 128, maxNote = -1;
        for (int v = 0; v < 16; ++v)
        {
            if (ui.voiceState[v] != 0 && ui.voiceNote[v] >= 0)
            {
                minNote = std::min(minNote, ui.voiceNote[v]);
                maxNote = std::max(maxNote, ui.voiceNote[v]);
            }
        }
        for (int v = 0; v < 16; ++v)
        {
            const int cx = v % 4, cy = v / 4;
            const ImVec2 p0(gx + cx * (cw + 4.0f), gy + cy * (ch + 4.0f));
            const ImVec2 p1(p0.x + cw, p0.y + ch);
            const bool on = ui.voiceState[v] != 0;
            dl->AddRectFilled(p0, p1, on ? t.bgElevated : t.bgInput, 2.0f);
            dl->AddRect(p0, p1, on ? ac(t.emerald, 0.55f) : t.border, 2.0f, 0, 1.0f);

            char nm[8] = "-";
            if (ui.voiceNote[v] >= 0)
                noteName(ui.voiceNote[v], nm, sizeof(nm));
            text(dl, ImVec2(p0.x + 4.0f, p0.y + 2.0f),
                 on ? t.emerald : t.textMuted, nm, 10.5f, monoFont());

            static const char* const states[5] =
                { "IDLE", "ACT", "REL", "STL", "PRM" };
            int st = ui.voiceState[v];
            if (st < 0 || st > 4) st = 0;
            text(dl, ImVec2(p0.x + 4.0f, p0.y + 14.0f),
                 on ? t.textSecond : t.textMuted, states[st], 8.5f, monoFont());

            if (on && ui.voiceNote[v] >= 0 && maxNote > minNote)
            {
                const float pan = static_cast<float>(ui.voiceNote[v] - minNote)
                                / static_cast<float>(maxNote - minNote);
                const float py = p1.y - 6.0f;
                dl->AddRectFilled(ImVec2(p0.x + 4.0f, py),
                                  ImVec2(p1.x - 4.0f, py + 2.0f), t.bgInput, 1.0f);
                const float px = p0.x + 4.0f + (p1.x - p0.x - 8.0f) * pan;
                dl->AddRectFilled(ImVec2(px - 1.5f, py - 1.0f),
                                  ImVec2(px + 1.5f, py + 3.0f), t.cyan);
            }
        }
    }

    /* --- Beatbox separation + 40-band live view. --- */
    panel(dl, c2, ImVec2(c2.x + w2, c2.y + sh.y), t.bgPanel, t.border, 3.0f, 1.0f);
    text(dl, ImVec2(c2.x + 12.0f, c2.y + 8.0f), t.text,
         "Beatbox & Spectrum", 11.0f);
    {
        const int bb = static_cast<int>(host.vizParam(PL_PARAM_BEATBOX_BYPASS) + 0.5f);
        const char* bbName = pl_params_choice_label(PL_PARAM_BEATBOX_BYPASS, bb);
        textRight(dl, ImVec2(c2.x + w2 - 12.0f, c2.y + 8.0f), t.amber,
                  (bbName != nullptr) ? bbName : "?", 10.5f, monoFont());
    }
    {
        char v[24];
        std::snprintf(v, sizeof(v), "%.1f dB", linearToDb(ui.bbHarmRms));
        drawMeterRow(dl, ImVec2(c2.x + 12.0f, c2.y + 30.0f), w2 - 24.0f,
                     "Harmonic RMS (-> Pitch)", v,
                     clampf((linearToDb(ui.bbHarmRms) + 60.0f) / 60.0f, 0.0f, 1.0f),
                     t.cyan);
        std::snprintf(v, sizeof(v), "%.1f dB", linearToDb(ui.bbPercRms));
        drawMeterRow(dl, ImVec2(c2.x + 12.0f, c2.y + 58.0f), w2 - 24.0f,
                     "Percussive RMS (-> Bypass)", v,
                     clampf((linearToDb(ui.bbPercRms) + 60.0f) / 60.0f, 0.0f, 1.0f),
                     t.amber);
    }
    {
        const float gx = c2.x + 12.0f;
        const float gy = c2.y + 92.0f;
        const float gw = w2 - 24.0f;
        const float gh = sh.y - 104.0f;
        if (gh > 30.0f)
        {
            dl->AddRectFilled(ImVec2(gx, gy), ImVec2(gx + gw, gy + gh),
                              IM_COL32(0x09, 0x0C, 0x11, 255), 2.0f);
            dl->AddRect(ImVec2(gx, gy), ImVec2(gx + gw, gy + gh), t.border,
                        2.0f, 0, 1.0f);
            text(dl, ImVec2(gx + 4.0f, gy + 2.0f), t.textMuted,
                 "40-Band Live Spectrum", 9.0f, monoFont());
            const int bands = 40;
            const float bw = gw / static_cast<float>(bands);
            for (int b = 0; b < bands; ++b)
            {
                const int bin0 = xrayBandBin0_[b];
                const int bin1 = xrayBandBin1_[b];
                float peak = kDbMin;
                for (int k = bin0; k <= bin1 && k < kBins; ++k)
                    peak = std::max(peak, specInSm_[k]);
                const float t01 = clampf((peak - kDbMin) / (kDbMax - kDbMin),
                                         0.0f, 1.0f);
                const float bh = (gh - 16.0f) * t01;
                dl->AddRectFilled(ImVec2(gx + b * bw + 1.0f, gy + gh - bh),
                                  ImVec2(gx + (b + 1) * bw - 1.0f, gy + gh - 2.0f),
                                  ac(t.cyan, 0.70f));
            }
        }
    }

    /* --- Protection & MIDI monitor. --- */
    panel(dl, c3, ImVec2(c3.x + w3, c3.y + sh.y), t.bgPanel, t.border, 3.0f, 1.0f);
    text(dl, ImVec2(c3.x + 12.0f, c3.y + 8.0f), t.text,
         "Protection & MIDI Monitor", 11.0f);
    {
        char txt[24];
        int note = ui.midiNote;
        char nm[8];
        noteName(note, nm, sizeof(nm));
        std::snprintf(txt, sizeof(txt), "MIDI Out: %s", nm);
        textRight(dl, ImVec2(c3.x + w3 - 12.0f, c3.y + 8.0f), t.cyan, txt, 10.5f,
                  monoFont());
    }
    {
        const float mx = c3.x + 12.0f;
        const float mw = w3 - 24.0f;
        char v[24];
        const float burstDb = linearToDb(ui.lpcBurstGain);
        std::snprintf(v, sizeof(v), "%.1f dB", burstDb);
        drawMeterRow(dl, ImVec2(mx, c3.y + 26.0f), mw, "LPC Attack Guard", v,
                     clampf(-burstDb / 30.0f, 0.0f, 1.0f), t.violet);
        const float agcDb = linearToDb(ui.agcGain);
        std::snprintf(v, sizeof(v), "%.1f dB", agcDb);
        drawMeterRow(dl, ImVec2(mx, c3.y + 50.0f), mw, "Auto AGC Gain", v,
                     clampf((agcDb + 24.0f) / 36.0f, 0.0f, 1.0f), t.emerald);
        const float peak = (host.vizTelemetry() != nullptr)
                           ? host.vizTelemetry()->getPeakOut() : 0.0f;
        std::snprintf(v, sizeof(v), "%s", (peak > 0.99f) ? "HIT" : "OK");
        drawMeterRow(dl, ImVec2(mx, c3.y + 74.0f), mw, "Peak Limiter (-0.3 dBFS)", v,
                     clampf(peak, 0.0f, 1.0f), t.rose);

        /* Transient bypass LED. */
        led(dl, ImVec2(mx + 5.0f, c3.y + 100.0f), 3.5f, t.amber,
            ui.transientBypassEnv > 1.0e-4f);
        text(dl, ImVec2(mx + 14.0f, c3.y + 94.0f), t.textSecond,
             "Transient Bypass active", 10.0f, uiFont());

        const float by = c3.y + 112.0f;
        std::snprintf(v, sizeof(v), "%d %%",
                      static_cast<int>(ui.modWheelIn * 100.0f + 0.5f));
        drawMeterRow(dl, ImVec2(mx, by), mw, "CC1 Mod Wheel", v,
                     clampf(ui.modWheelIn, 0.0f, 1.0f), t.cyan);
        std::snprintf(v, sizeof(v), "%d %%",
                      static_cast<int>(ui.aftertouchIn * 100.0f + 0.5f));
        drawMeterRow(dl, ImVec2(mx, by + 24.0f), mw, "Aftertouch (Ch/Poly)", v,
                     clampf(ui.aftertouchIn, 0.0f, 1.0f), t.amber);

        const bool tallXray = sh.y >= 210.0f;
        char pb[48];
        std::snprintf(pb, sizeof(pb), "Pitch Wheel: %+.2f", ui.pitchWheelIn);
        text(dl, ImVec2(mx, by + (tallXray ? 48.0f : 46.0f)), t.textSecond,
             pb, 10.0f, monoFont());
        if (tallXray)
        {
            textRight(dl, ImVec2(c3.x + w3 - 12.0f, by + 48.0f),
                      ui.sustainIn ? t.emerald : t.textMuted,
                      ui.sustainIn ? "CC64 Sustain: ON" : "CC64 Sustain: OFF",
                      10.0f, monoFont());
            led(dl, ImVec2(mx + 5.0f, by + 64.0f), 3.5f, t.rose,
                peak > 0.99f);
            text(dl, ImVec2(mx + 14.0f, by + 58.0f), t.textSecond,
                 "Limiter Ceiling", 10.0f, uiFont());
        }
        else
        {
            text(dl, ImVec2(mx, by + 62.0f),
                 ui.sustainIn ? t.emerald : t.textMuted,
                 ui.sustainIn ? "Sustain: ON" : "Sustain: OFF",
                 10.0f, monoFont());
        }
    }
}

/* ------------------------------------------------------------------ */
/*                              Public draw                           */
/* ------------------------------------------------------------------ */
void DpfVizStage::draw(DpfVizHost& host, ImVec2 pos, ImVec2 size, float dt)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    lastDt_ = dt;

    /* WP-89: leaving the spectrum tab mid-drag must not leave the host edit
     * gesture open or the split line stuck to the cursor. */
    if (tab_ != TabSpectrum)
        cancelSplitDrag(host);

    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgPlugin, t.border,
          4.0f, 1.0f);
    drawStageHeader(host, pos, size);

    PL_UiState ui {};
    bool haveUi = false;
    if (host.vizTelemetry() != nullptr)
        haveUi = host.vizTelemetry()->getUi(ui);

    /* Sample the pitch history at ~60 Hz. */
    sampleAccum_ += dt;
    const float perc = haveUi ? ui.bbPercRms : 0.0f;
    const bool hit = perc > 0.02f && perc > lastPercRms_ * 1.6f;
    if (sampleAccum_ >= (1.0f / 60.0f) || histCount_ == 0)
    {
        pushHistory(ui, perc, host.vizParam(PL_PARAM_A4));
        hist_[ (histWrite_ - 1 + kHistoryCapacity) % kHistoryCapacity ].percHit
            = hit ? 1 : 0;
        lastPercRms_ = perc;
        sampleAccum_ = 0.0f;
    }

    const ImVec2 content(pos.x + 10.0f, pos.y + 48.0f);
    const ImVec2 csize(size.x - 20.0f, size.y - 58.0f);
    if (csize.y < 40.0f)
        return;

    switch (tab_)
    {
    case TabPitch:     drawPitch(host, content, csize, ui); break;
    case TabSpectrum:  drawSpectrum(host, content, csize, ui); break;
    case TabWaterfall: drawWaterfall(host, content, csize, ui); break;
    case TabXray:      drawXray(host, content, csize, ui); break;
    default: break;
    }
}

} // namespace pldpf
