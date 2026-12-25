/*
 * PitchLab - DPF Lab UI visualization: Waterfall tab + GL texture.
 */
#include "DpfVizStage.hpp"
#include "DpfVizStageInternal.hpp"

#include "DpfTelemetryBridge.hpp"
#include "DpfUiStyle.hpp"
#include "pl_chord_detect.h"
#include "pl_fft.h"
#include "pl_formant.h"
#include "pl_lpc.h"
#include "pl_params.h"
#include "pl_humanize.h"
#include "pl_voice_char.h"

#if defined(__APPLE__)
#include <OpenGL/gl3.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <GL/gl.h>
#else
#include <GL/gl.h>
#endif

#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace pldpf {

using namespace viz_detail;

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
    GLint prevTex = 0;
    GLint prevAlign = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevAlign);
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
    glPixelStorei(GL_UNPACK_ALIGNMENT, prevAlign);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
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
    /* WP-120: keep the last waterfall image frozen during an offline bounce:
     * zero copyRecent(), zero FFT, zero glTexSubImage2D(). */
    if (offlinePaused_) return;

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

    {
        GLint prevTex = 0;
        GLint prevAlign = 4;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevAlign);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tex_));
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, texWrite_, 0, 1, kWfH, GL_RGB,
                        GL_UNSIGNED_BYTE, column_);
        glPixelStorei(GL_UNPACK_ALIGNMENT, prevAlign);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    }
    texWrite_ = (texWrite_ + 1) % kWfW;
}

void DpfVizStage::releaseGlResources()
{
    if (tex_ != 0)
    {
        GLuint id = static_cast<GLuint>(tex_);
        glDeleteTextures(1, &id);
        tex_ = 0;
    }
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
        const uint64_t wp = (tel != nullptr) ? tel->writePosition() : 0u;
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

} // namespace pldpf
