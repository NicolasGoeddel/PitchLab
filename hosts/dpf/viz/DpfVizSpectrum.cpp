/*
 * PitchLab - DPF Lab UI visualization: Spectrum & Formant tab.
 */
#include "DpfVizStage.hpp"
#include "DpfVizStageInternal.hpp"

#include "DpfTelemetryBridge.hpp"
#include "DpfUiStyle.hpp"
#include "pl_chord_detect.h"
#include "pl_fft.h"
#include "pl_formant.h"
#include "pl_lpc.h"
#include "pl_multires.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_humanize.h"
#include "pl_voice_char.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace pldpf {

using namespace viz_detail;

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
        const int baseFft = 1024 << (fftChoice < 0 ? 0 : (fftChoice > 3 ? 3 : fftChoice));
        int nfft = pl_poly_engine_effective_fft_size(baseFft, sr);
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
            nActive = pl_multires_resolve_short_fft(nfft, sc, sr);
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
    const int baseFft = 1024 << (fftChoice < 0 ? 0 : (fftChoice > 3 ? 3 : fftChoice));
    const int nfft = pl_poly_engine_effective_fft_size(baseFft, sr);
    const char* motorName = pl_params_choice_label(PL_PARAM_ENGINE_MOTOR, motor);
    if (motorName == nullptr) motorName = "?";
    if (motor == 4)
    {
        const int sc = static_cast<int>(host.vizParam(PL_PARAM_MULTIRES_SHORT_FFT) + 0.5f);
        const int nShort = pl_multires_resolve_short_fft(nfft, sc, sr);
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

} // namespace pldpf
