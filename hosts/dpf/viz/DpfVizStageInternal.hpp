/*
 * PitchLab - DPF Lab UI visualization stage: shared internal helpers.
 *
 * Audit E / P1.8c: constants and small inline math/drawing helpers shared by
 * the five DpfVizStage translation units (Stage, Pitch, Spectrum, Waterfall,
 * X-Ray). No public API lives here.
 */
#ifndef PL_DPF_VIZ_STAGE_INTERNAL_HPP_INCLUDED
#define PL_DPF_VIZ_STAGE_INTERNAL_HPP_INCLUDED

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "imgui.h"

#include "DpfUiStyle.hpp"
#include "pl_instance.h"

namespace pldpf {
namespace viz_detail {

inline constexpr float kPi = 3.14159265358979323846f;
inline constexpr float kFMin = 40.0f;
inline constexpr float kFMax = 16000.0f;
inline constexpr float kDbMin = -90.0f;
inline constexpr float kDbMax = 0.0f;
inline constexpr int kVizBins = 1025;

inline float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline float lerp(float a, float b, float t) { return a + (b - a) * t; }

inline bool isWhiteKey(int note)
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

inline float freqToX(float hz, Rect r)
{
    const float t = std::log(clampf(hz, kFMin, kFMax) / kFMin)
                  / std::log(kFMax / kFMin);
    return r.x + t * r.w;
}

inline float xToFreq(float x, Rect r)
{
    const float t = clampf((x - r.x) / r.w, 0.0f, 1.0f);
    return kFMin * std::pow(kFMax / kFMin, t);
}

inline float dbToY(float db, Rect r)
{
    const float t = (clampf(db, kDbMin, kDbMax) - kDbMin) / (kDbMax - kDbMin);
    return r.y + r.h * (1.0f - t);
}

inline void drawMeterRow(ImDrawList* dl, ImVec2 pos, float width,
                         const char* label, const char* value, float v01,
                         ImU32 color)
{
    const Theme& t = theme();
    text(dl, pos, t.textSecond, label, 10.5f, uiFont());
    const float tw = textWidth(value, 10.5f, monoFont());
    text(dl, ImVec2(pos.x + width - tw, pos.y), color, value, 10.5f, monoFont());
    const ImVec2 bmin(pos.x, pos.y + 14.0f);
    const ImVec2 bmax(pos.x + width, pos.y + 20.0f);
    meter(dl, bmin, bmax, v01, color, t.bgInput, false);
}

inline double stageNow()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

/* Uses the log-frequency lookup tables built in rebuildTables(): bin0/bin1
 * are clamped bin indices, frac is the interpolation weight. */
inline void drawSpectrumCurve(ImDrawList* dl, const float* db,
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
inline void drawSpectrumBand(ImDrawList* dl, const float* loDb,
                             const float* hiDb, const float* bin0,
                             const float* bin1, const float* frac, Rect r,
                             ImU32 color)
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

/* Resample a dB envelope in the log-frequency domain. `alpha` > 1 moves the
 * peaks up, < 1 down; clamped to the same [0.25, 4.0] range as the DSP. */
inline void warpEnvelopeDb(const float* srcDb, float alpha, float* dstDb)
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
inline float bandMeanDb(const float* db, double sr)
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
inline void computeVoiceWarpRange(const PL_UiState& ui, int fmode,
                                  float formantShift, float humAmt,
                                  float humSpreadPct, float fallbackFactor,
                                  float* outCenter, float* outMin,
                                  float* outMax)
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
inline void buildFormantCorridor(const float* baseDb, float minA, float maxA,
                                 const float* centerDb, float* loDb,
                                 float* hiDb)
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

} // namespace viz_detail
} // namespace pldpf

#endif /* PL_DPF_VIZ_STAGE_INTERNAL_HPP_INCLUDED */
