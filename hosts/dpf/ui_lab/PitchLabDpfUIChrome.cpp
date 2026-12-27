/*
 * PitchLab - DPF Lab UI chrome: header, signal chain, quick bar, deck tabs
 *
 * WP-106: structural split of the former single-file UI implementation.
 * Behaviour, layout, widget IDs and persistence are unchanged.
 */
#include "PitchLabDpfUI.hpp"
#include "PitchLabDpfUIInternal.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"

#include "DpfUiStyle.hpp"
#include "pl_beatbox_sep.h"
#include "pl_buildinfo.h"
#include "pl_chord_detect.h"
#include "pl_midi_types.h"
#include "pl_freeze.h"
#include "pl_harmony.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"

START_NAMESPACE_DISTRHO
using namespace pldpf;
using namespace pldpf::ui_detail;

// ---------------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawHeader(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 cursorSave = ImGui::GetCursorScreenPos();
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgPanel, t.border,
          3.0f, 1.0f);

    /* Brand. */
    const ImVec2 mark(pos.x + kBandPadX, pos.y + 11.0f);
    panel(dl, mark, ImVec2(mark.x + 28.0f, mark.y + 28.0f), ac(t.cyan, 0.12f),
          t.cyan, 3.0f, 1.0f);
    text(dl, ImVec2(mark.x + 8.0f, mark.y + 7.0f), t.cyan, "PL", 12.0f, monoFont());
    text(dl, ImVec2(mark.x + 38.0f, pos.y + 8.0f), t.text, "PitchLab", 15.0f);
    const float brandRight = mark.x + 38.0f + textWidth("PitchLab", 15.0f);

    /* WP-94: free the header for the preset bar on narrow windows. */
    if (size.x >= 940.0f)
        text(dl, ImVec2(mark.x + 38.0f, pos.y + 28.0f), t.textSecond,
             "Modular Realtime Pitch & Harmonizer Lab", 10.0f);

    /* Paket I.4b: the build tag sits right next to the wordmark and is hidden
     * on narrow windows so it never crowds the telemetry tiles. */
    if (size.x >= 1060.0f)
    {
        char build[64];
        std::snprintf(build, sizeof(build), "v%s · %.8s", PL_BUILD_VERSION,
                      PL_BUILD_GIT_HASH);
        const float vx = brandRight + 10.0f;
        text(dl, ImVec2(vx, pos.y + 12.0f), t.textMuted, build, 9.5f,
             monoFont());
    }

    const double sr = (plugin != nullptr) ? plugin->uiSampleRate() : 48000.0;
    const uint32_t lat = (plugin != nullptr) ? plugin->uiReportedLatency() : 0u;
    const double totalMs = (sr > 0.0) ? (1000.0 * static_cast<double>(lat) / sr) : 0.0;
    const int bb = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
    const int bbSmp = (bb > 0) ? pl_beatbox_sep_nominal_latency(sr) : 0;
    const double bbMs = (sr > 0.0) ? (1000.0 * static_cast<double>(bbSmp) / sr) : 0.0;
    const double engMs = std::max(0.0, totalMs - bbMs);

    /* Paket I.4b: uniform 34 px telemetry tiles, right to left:
     * OUT | DSP | LATENCY | SR. */
    const float tileY   = pos.y + 8.0f;
    const float tileH   = 34.0f;
    const float tileGap = 8.0f;
    const float inner   = 10.0f;
    float tx = pos.x + size.x - kBandPadX;

    /* Tile 4 - OUT (stereo peak meter, L and R independent). */
    {
        const float w = 88.0f;
        const ImVec2 mn(tx - w, tileY);
        const ImVec2 mx(tx, tileY + tileH);
        panel(dl, mn, mx, t.bgInput, t.border, 3.0f, 1.0f);
        const float peakL = (plugin != nullptr)
            ? clampf(plugin->telemetry().getPeakOutL(), 0.0f, 1.0f) : 0.0f;
        const float peakR = (plugin != nullptr)
            ? clampf(plugin->telemetry().getPeakOutR(), 0.0f, 1.0f) : 0.0f;
        const float peakMax = std::max(peakL, peakR);
        const bool clipL = peakL > 0.98f;
        const bool clipR = peakR > 0.98f;
        const bool clip = clipL || clipR;
        char peakTxt[24];
        if (peakMax <= 1.0e-5f)
            std::snprintf(peakTxt, sizeof(peakTxt), "-inf");
        else if (clip)
            std::snprintf(peakTxt, sizeof(peakTxt), "CLIP");
        else
            std::snprintf(peakTxt, sizeof(peakTxt), "%.0f dB",
                          linearToDb(peakMax));
        text(dl, ImVec2(mn.x + inner, tileY + 4.0f), t.textMuted, "OUT",
             8.5f, monoFont());
        textRight(dl, ImVec2(mx.x - inner, tileY + 4.0f),
                  clip ? t.rose : t.textMuted, peakTxt, 8.5f, monoFont());
        const float barL = mn.x + inner;
        const float barR = mx.x - inner;
        meter(dl, ImVec2(barL, tileY + 18.0f), ImVec2(barR, tileY + 22.0f),
              peakL, clipL ? t.rose : t.emerald, t.bgElevated, false);
        meter(dl, ImVec2(barL, tileY + 24.0f), ImVec2(barR, tileY + 28.0f),
              peakR, clipR ? t.rose : t.emerald, t.bgElevated, false);
        tx -= w + tileGap;
    }

    /* Tile 3 - DSP load with colour-coded bar. */
    {
        const float w = 92.0f;
        const ImVec2 mn(tx - w, tileY);
        const ImVec2 mx(tx, tileY + tileH);
        panel(dl, mn, mx, t.bgInput, t.border, 3.0f, 1.0f);
        const float pct = (plugin != nullptr)
            ? clampf(plugin->telemetry().getDspLoad(), 0.0f, 999.0f) : 0.0f;
        const ImU32 col = (pct > 80.0f) ? t.rose
                        : ((pct >= 50.0f) ? t.amber : t.emerald);
        char pctTxt[24];
        std::snprintf(pctTxt, sizeof(pctTxt), "%.0f%%", pct);
        text(dl, ImVec2(mn.x + inner, tileY + 4.0f), t.textMuted, "DSP",
             8.5f, monoFont());
        textRight(dl, ImVec2(mx.x - inner, tileY + 4.0f), col, pctTxt,
                  9.5f, monoFont());
        const float barL = mn.x + inner;
        const float barR = mx.x - inner;
        const float barY = tileY + 20.0f;
        dl->AddRectFilled(ImVec2(barL, barY), ImVec2(barR, barY + 6.0f),
                          t.bgElevated, 2.0f);
        const float fillW = (barR - barL) * clampf(pct / 100.0f, 0.0f, 1.0f);
        if (fillW > 0.5f)
            dl->AddRectFilled(ImVec2(barL, barY),
                              ImVec2(barL + fillW, barY + 6.0f), col, 2.0f);
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(mn, mx))
            ImGui::SetTooltip("Audio-thread CPU load relative to host buffer "
                              "budget (green <50%%, amber 50-80%%, red >80%%).");
        tx -= w + tileGap;
    }

    /* Tile 2 - LATENCY (engine + beatbox breakdown). */
    {
        const float w = 128.0f;
        const ImVec2 mn(tx - w, tileY);
        const ImVec2 mx(tx, tileY + tileH);
        panel(dl, mn, mx, t.bgInput, t.border, 3.0f, 1.0f);
        char split[32];
        if (bb > 0)
            std::snprintf(split, sizeof(split), "%.0f+%.0f", engMs, bbMs);
        else
            std::snprintf(split, sizeof(split), "%u smp", lat);
        char totalTxt[32];
        std::snprintf(totalTxt, sizeof(totalTxt), "%.1f ms", totalMs);
        text(dl, ImVec2(mn.x + inner, tileY + 4.0f), t.textMuted, "LATENCY",
             8.5f, monoFont());
        textRight(dl, ImVec2(mx.x - inner, tileY + 4.0f), t.textMuted, split,
                  8.5f, monoFont());
        text(dl, ImVec2(mn.x + inner, tileY + 17.0f), t.text, totalTxt, 11.0f,
             monoFont());
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(mn, mx))
            ImGui::SetTooltip("Total: %.1f ms (%u smp) — Engine %.1f ms + "
                              "Beatbox %.1f ms", totalMs, lat, engMs, bbMs);
        tx -= w + tileGap;
    }

    /* Tile 1 - SR. */
    {
        const float w = 86.0f;
        const ImVec2 mn(tx - w, tileY);
        const ImVec2 mx(tx, tileY + tileH);
        panel(dl, mn, mx, t.bgInput, t.border, 3.0f, 1.0f);
        char srTxt[32];
        std::snprintf(srTxt, sizeof(srTxt), "%.1f kHz", sr / 1000.0);
        text(dl, ImVec2(mn.x + inner, tileY + 4.0f), t.textMuted, "SR",
             8.5f, monoFont());
        text(dl, ImVec2(mn.x + inner, tileY + 17.0f), t.text, srTxt, 11.0f,
             monoFont());
        tx -= w;
    }

    /* WP-94: preset strip immediately left of SR. A flashing SWAP badge is
     * placed between the strip and SR only when the remaining space is still
     * wide enough; otherwise it is skipped so nothing can overlap at 760 px. */
    const float swapWidth = textWidth("SWAP 15 ms", 10.5f, monoFont()) + 10.0f;
    float presetRight = tx - tileGap;
    if (nowSeconds() < swapFlashUntil_)
    {
        const float swapLeft = tx - tileGap - swapWidth;
        if (swapLeft - 10.0f - brandRight >= 150.0f)
        {
            const float a = 0.55f + 0.45f * static_cast<float>(
                0.5 + 0.5 * std::sin(nowSeconds() * 22.0));
            const ImVec2 bmin(swapLeft, tileY + (tileH - 22.0f) * 0.5f);
            badge(dl, bmin, "SWAP 15 ms", ac(t.amber, a), ac(t.amber, 0.16f),
                  ac(t.amber, 0.55f), 22.0f);
            presetRight = swapLeft - tileGap;
        }
    }

    const float availableW = std::max(0.0f, presetRight - brandRight - 10.0f);
    const float presetW = clampf(availableW, 0.0f, 310.0f);
    if (presetW >= 120.0f)
    {
        const float padX = 5.0f;
        const float arrowW = 24.0f;
        const float iconW = 28.0f;
        const float plusW = 28.0f;
        const float nameW = std::max(24.0f,
            presetW - (2.0f * padX + 2.0f * arrowW + iconW + plusW));

        const float presetLeft = presetRight - presetW;
        const float contentTop = tileY + 3.0f;
        const float contentBottom = tileY + tileH - 3.0f;
        const float contentH = contentBottom - contentTop;
        const float centerY = tileY + tileH * 0.5f;
        const bool stepEnabled = !presetMgr_.presets().empty();
        const bool saveEnabled = !activePresetName_.empty()
            && presetMgr_.findByName(activePresetName_) != nullptr;

        /* One shared dark field for the whole preset strip. */
        panel(dl, ImVec2(presetLeft, tileY),
              ImVec2(presetRight, tileY + tileH),
              t.bgInput, t.border, 3.0f, 1.0f);

        auto drawChevron = [&](float cx, bool left, ImU32 col) {
            const float sx = left ? 3.8f : -3.8f;
            const float ex = left ? -3.8f : 3.8f;
            dl->AddLine(ImVec2(cx + sx, centerY - 4.5f),
                        ImVec2(cx + ex, centerY), col, 1.8f);
            dl->AddLine(ImVec2(cx + ex, centerY),
                        ImVec2(cx + sx, centerY + 4.5f), col, 1.8f);
        };

        auto drawSaveGlyph = [&](float cx, ImU32 col) {
            /* Download/save glyph: down arrow into a tray. */
            dl->AddLine(ImVec2(cx, centerY - 7.0f),
                        ImVec2(cx, centerY + 2.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx - 4.0f, centerY - 2.0f),
                        ImVec2(cx, centerY + 2.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx + 4.0f, centerY - 2.0f),
                        ImVec2(cx, centerY + 2.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx - 6.0f, centerY + 4.0f),
                        ImVec2(cx - 6.0f, centerY + 8.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx - 6.0f, centerY + 8.0f),
                        ImVec2(cx + 6.0f, centerY + 8.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx + 6.0f, centerY + 8.0f),
                        ImVec2(cx + 6.0f, centerY + 4.0f), col, 1.8f);
        };

        auto hoverZone = [&](const char* id, float zx, float zw,
                             bool enabled) -> bool {
            ImGui::SetCursorScreenPos(ImVec2(zx, contentTop));
            ImGui::InvisibleButton(id, ImVec2(zw, contentH));
            const bool hovered = ImGui::IsItemHovered();
            if (hovered && enabled)
                dl->AddRectFilled(ImVec2(zx + 1.0f, contentTop + 1.0f),
                                  ImVec2(zx + zw - 1.0f, contentBottom - 1.0f),
                                  t.bgHover, 2.0f);
            return hovered;
        };

        float zx = presetLeft + padX;

        const bool prevHovered = hoverZone("##presetPrev", zx, arrowW,
                                           stepEnabled);
        drawChevron(zx + arrowW * 0.5f, true,
                    (prevHovered && stepEnabled)
                        ? t.cyan
                        : (stepEnabled ? t.textSecond : ac(t.textMuted, 0.7f)));
        if (prevHovered)
            ImGui::SetTooltip("Previous preset");
        if (stepEnabled && ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            stepPreset(-1);
            requestThrottledRepaint();
        }
        zx += arrowW;

        const bool nameHovered = hoverZone("##presetName", zx, nameW, true);
        const bool dirty = isPresetDirty();
        const std::string label = activePresetName_.empty()
            ? "No Preset" : activePresetName_;
        const float maxTextW = std::max(8.0f,
            nameW - 8.0f - (dirty ? 9.0f : 0.0f));
        std::string clipped = label;
        if (textWidth(clipped.c_str(), 11.0f, uiFont()) > maxTextW)
        {
            while (!clipped.empty()
                   && textWidth((clipped + "...").c_str(), 11.0f, uiFont())
                          > maxTextW)
                clipped.pop_back();
            clipped += "...";
        }
        const float nameTextW = textWidth(clipped.c_str(), 11.0f, uiFont());
        const float groupW = nameTextW + (dirty ? 9.0f : 0.0f);
        const float groupLeft = zx + (nameW - groupW) * 0.5f;
        const float textY = tileY + (tileH - 11.0f * 1.28f) * 0.5f - 0.5f;
        dl->PushClipRect(ImVec2(zx + 3.0f, contentTop),
                         ImVec2(zx + nameW - 3.0f, contentBottom), true);
        text(dl, ImVec2(groupLeft, textY),
             activePresetName_.empty()
                 ? t.textMuted
                 : (nameHovered ? t.cyan : t.text),
             clipped.c_str(), 11.0f, uiFont());
        dl->PopClipRect();
        if (dirty)
            dl->AddCircleFilled(ImVec2(groupLeft + nameTextW + 5.0f, centerY),
                                3.0f, t.amber, 12);
        if (nameHovered)
            ImGui::SetTooltip("Open Presets");
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            openPresetsModal(false, false);
            requestThrottledRepaint();
        }
        zx += nameW;

        const bool nextHovered = hoverZone("##presetNext", zx, arrowW,
                                           stepEnabled);
        drawChevron(zx + arrowW * 0.5f, false,
                    (nextHovered && stepEnabled)
                        ? t.cyan
                        : (stepEnabled ? t.textSecond : ac(t.textMuted, 0.7f)));
        if (nextHovered)
            ImGui::SetTooltip("Next preset");
        if (stepEnabled && ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            stepPreset(1);
            requestThrottledRepaint();
        }
        zx += arrowW;

        const bool saveHovered = hoverZone("##presetSave", zx, iconW,
                                           saveEnabled);
        drawSaveGlyph(zx + iconW * 0.5f,
                      (saveHovered && saveEnabled)
                          ? t.cyan
                          : (saveEnabled ? t.textSecond : ac(t.textMuted, 0.7f)));
        if (saveHovered)
            ImGui::SetTooltip("%s", saveEnabled
                                        ? "Overwrite active preset"
                                        : "Select or create a preset first");
        if (saveEnabled && ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            saveActivePreset();
            requestThrottledRepaint();
        }
        zx += iconW;

        const bool plusHovered = hoverZone("##presetAdd", zx, plusW, true);
        {
            const float cxp = zx + plusW * 0.5f;
            const ImU32 pc = plusHovered ? t.cyan : t.textSecond;
            dl->AddLine(ImVec2(cxp - 5.5f, centerY),
                        ImVec2(cxp + 5.5f, centerY), pc, 2.6f);
            dl->AddLine(ImVec2(cxp, centerY - 5.5f),
                        ImVec2(cxp, centerY + 5.5f), pc, 2.6f);
        }
        if (plusHovered)
            ImGui::SetTooltip("Save current settings as new preset");
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            openPresetsModal(true, true);
            requestThrottledRepaint();
        }
    }

    ImGui::SetCursorScreenPos(cursorSave);
}

// ---------------------------------------------------------------------------
// Signal chain
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawChain(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgChain, t.border,
          3.0f, 1.0f);

    /* WP-99c: sieben Karten. Die Humanize-Stufe sitzt jetzt an Index 3,
     * Pitch Engine/Formant/Mix ruecken auf 4/5/6. */
    static const char* const titles[7] = {
        "1. Input & Detect", "2. Beatbox Pre", "3. Pitch & Harmony",
        "4. Humanize", "5. Pitch Engine", "6. Formant", "7. Mix & Out"
    };
    static const char* const titlesShort[7] = {
        "1. Input", "2. Beatbox", "3. Pitch", "4. Humanize",
        "5. Engine", "6. Formant", "7. Mix"
    };
    static const ImU32 colors[7] = {
        IM_COL32(0x22, 0xD3, 0xEE, 255), IM_COL32(0xF5, 0x9E, 0x0B, 255),
        IM_COL32(0x34, 0xD3, 0x99, 255), IM_COL32(0xF5, 0x9E, 0x0B, 255),
        IM_COL32(0x22, 0xD3, 0xEE, 255), IM_COL32(0xD9, 0x46, 0xEF, 255),
        IM_COL32(0x34, 0xD3, 0x99, 255)
    };
    static const int targets[7] = {
        DeckDetection, DeckFormant, DeckVoices, DeckHumanize,
        DeckEngine, DeckFormant, DeckVoices
    };

    const float gap = 6.0f;
    const float innerW = size.x - 12.0f;
    const float minCardW = 136.0f;
    const float needW = 7.0f * minCardW + 6.0f * gap;
    const bool scrollStrip = (innerW < needW);
    const float cardW = scrollStrip ? minCardW
                                    : (innerW - 6.0f * gap) / 7.0f;
    const bool compactChain = scrollStrip || (size.x < 900.0f);

    /* At normal desktop widths all seven cards fit without a scrollbar. On
     * narrow windows the same cards become a crisp horizontal scroll strip
     * (vertical wheel is converted to horizontal scrolling). */
    ImVec2 origin;
    if (scrollStrip)
    {
        ImGui::SetCursorScreenPos(pos);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::BeginChild("##signalChainScroll", ImVec2(size.x, size.y), false,
                          ImGuiWindowFlags_HorizontalScrollbar
                              | ImGuiWindowFlags_NoBackground);
        ImGui::PopStyleVar();
        dl = ImGui::GetWindowDrawList();
        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows))
        {
            const float wheel = ImGui::GetIO().MouseWheel;
            if (wheel != 0.0f)
                ImGui::SetScrollX(ImGui::GetScrollX() - wheel * 48.0f);
        }
        ImGui::SetCursorPos(ImVec2(6.0f, 6.0f));
        origin = ImGui::GetCursorScreenPos();
    }
    else
    {
        ImGui::SetCursorScreenPos(ImVec2(pos.x + 6.0f, pos.y + 6.0f));
        origin = ImGui::GetCursorScreenPos();
    }
    const float cardH = size.y - 12.0f
        - (scrollStrip ? ImGui::GetStyle().ScrollbarSize : 0.0f);

    const double humAmt = values[PL_PARAM_HUMANIZE_AMOUNT];
    if (humAmt > 0.5)
        humanizeLastNonZero_ = static_cast<float>(humAmt);

    char v0[32], s0[64], v1[32], s1[64], v2[40], s2[64], v3[40], s3[64];
    char v4[40], s4[64], v5[40], s5[64], v6[32], s6[64];
    char nm[8];
    bool chain3Overflow = false;
    int chain3MaxV = 0;

    if (haveUi_ && ui_.voiced)
    {
        noteName(ui_.note, nm, sizeof(nm));
        std::snprintf(v0, sizeof(v0), "%s · %.1f Hz", nm, ui_.f0);
        std::snprintf(s0, sizeof(s0), "conf %.2f · voiced · %+.1f ct",
                      ui_.confidence, ui_.cents);
    }
    else
    {
        std::snprintf(v0, sizeof(v0), "- . -");
        std::snprintf(s0, sizeof(s0), "conf %.2f · unvoiced",
                      haveUi_ ? ui_.confidence : 0.0f);
    }

    {
        const int bb = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
        const char* name = choiceLabel(PL_PARAM_BEATBOX_BYPASS);
        const double addMs = (bb > 0) ? (1000.0
            * pl_beatbox_sep_nominal_latency(vizSampleRate()) / vizSampleRate()) : 0.0;
        std::snprintf(v1, sizeof(v1), "%s", name);
        if (bb > 0)
            std::snprintf(s1, sizeof(s1), "+%.1f ms · active", addMs);
        else
            std::snprintf(s1, sizeof(s1), "0 ms · bypassed");
    }

    {
        const int src = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        const char* srcName = choiceLabel(PL_PARAM_PITCH_SOURCE);
        const int maxV = static_cast<int>(values[PL_PARAM_MAX_VOICES] + 0.5f);
        const int act = haveUi_ ? ui_.activeVoices : 0;
        chain3Overflow = (src == PL_SRC_MIDI_POLY && haveUi_ && ui_.voiceLimitOverflow > 0);
        chain3MaxV = maxV;
        /* WP-100: kompakter Unison-Tag fuer Karte 3. */
        const int uMode =
            static_cast<int>(values[PL_PARAM_VOICE_UNISON] + 0.5f);
        char uTag[12];
        uTag[0] = '\0';
        if (uMode > 0 && src >= 2 && src <= 5)
            std::snprintf(uTag, sizeof(uTag), (uMode == PL_UNISON_FILL)
                              ? " \xc2\xb7 Fill" : " \xc2\xb7 %dx", uMode + 1);
        if (src == 5)
        {
            PL_ChordInfo ci {};
            char sym[24];
            ci.valid = haveUi_ && ui_.harmonyMask != 0 && ui_.chordRootPc >= 0;
            ci.held = haveUi_ ? ui_.chordHeld : 0;
            ci.rootPc = haveUi_ ? ui_.chordRootPc : -1;
            ci.bassPc = haveUi_ ? ui_.chordBassPc : -1;
            ci.quality = haveUi_ ? static_cast<PL_ChordQuality>(ui_.chordQuality)
                                 : PL_CHORD_NONE;
            ci.pcMask = haveUi_ ? ui_.harmonyMask : 0;
            pl_chord_format_name(&ci, sym, sizeof(sym));
            if (sym[0] == '\0')
                std::snprintf(sym, sizeof(sym), "Wait");
            std::snprintf(v2, sizeof(v2), "Chord · %s · %d/%d", sym, act, maxV);
            std::snprintf(s2, sizeof(s2), "%s · Hold %s%s",
                          choiceLabel(PL_PARAM_HARMONY_VOICING),
                          (values[PL_PARAM_HARMONY_CHORD_HOLD] > 0.5f)
                              ? "ON" : "OFF", uTag);
        }
        else if (src == 4)
        {
            std::snprintf(v2, sizeof(v2), "Scale · %s %s · %d/%d",
                          choiceLabel(PL_PARAM_HARMONY_KEY),
                          choiceLabel(PL_PARAM_HARMONY_SCALE), act, maxV);
            std::snprintf(s2, sizeof(s2), "%s · Glide %d ms%s",
                          choiceLabel(PL_PARAM_HARMONY_VOICING),
                          static_cast<int>(values[PL_PARAM_GLIDE_MS] + 0.5f),
                          uTag);
        }
        else
        {
            /* WP-99b: Fixed Stack ist ebenfalls mehrstimmig. WP-100: MIDI Mono
             * zeigt mit aktivem Unison den echten Stimmenzaehler statt "1/1". */
            const bool multiVoice = (src == 3 || src == PL_SRC_FIXED_STACK
                                     || (src == 2 && uMode > 0));
            const char* modeName = srcName;
            if (compactChain && src == 2) modeName = "Mono";
            else if (compactChain && src == 3) modeName = "Poly";
            if (chain3Overflow) {
                if (compactChain)
                    std::snprintf(v2, sizeof(v2), "%s · %d/%d!", modeName, act, maxV);
                else
                    std::snprintf(v2, sizeof(v2), "%s · %d/%d (+%d!)", modeName, act, maxV,
                                  static_cast<int>(ui_.voiceLimitOverflow));
            }
            else {
                std::snprintf(v2, sizeof(v2), "%s · %d/%d%s", modeName,
                              multiVoice ? act : (act > 0 ? 1 : 0), multiVoice ? maxV : 1,
                              (src == 2 || src == 3) ? uTag : "");
            }
            std::snprintf(s2, sizeof(s2), "Factor %.3fx · Glide %d ms",
                          haveUi_ ? ui_.effectiveFactor : 1.0f,
                          static_cast<int>(values[PL_PARAM_GLIDE_MS] + 0.5f));
        }
    }

    {
        /* WP-99c: Humanize-Karte mit Schnell-Aus/Ein und kompakter
         * Zusammenfassung von Formant Spread und Attack Retrigger. */
        const double fmtPct = values[PL_PARAM_HUMANIZE_FORMANT_SPREAD];
        const double retrigMs = values[PL_PARAM_HUMANIZE_RETRIGGER_MS];
        if (humAmt > 0.5)
        {
            std::snprintf(v3, sizeof(v3), "%.0f %%", humAmt);
            if (retrigMs > 0.5)
                std::snprintf(s3, sizeof(s3), "Fmt %.0f%% · %.0f ms",
                              fmtPct, retrigMs);
            else
                std::snprintf(s3, sizeof(s3), "Fmt %.0f%% · %.0f/%.0f",
                              fmtPct, values[PL_PARAM_HUMANIZE_TIMING_MS],
                              values[PL_PARAM_HUMANIZE_DETUNE_CENTS]);
        }
        else
        {
            std::snprintf(v3, sizeof(v3), "Off");
            std::snprintf(s3, sizeof(s3), "Bypassed");
        }
    }

    {
        const double sr = vizSampleRate();
        const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
        const char* name = choiceLabel(PL_PARAM_ENGINE_MOTOR);
        std::snprintf(v4, sizeof(v4), "%s", name);
        if (motor == 4)
        {
            const int f = static_cast<int>(values[PL_PARAM_FFT_SIZE] + 0.5f);
            const int baseFft = 1024 << (f < 0 ? 0 : (f > 3 ? 3 : f));
            const int effFft = pl_poly_engine_effective_fft_size(baseFft, sr);
            std::snprintf(s4, sizeof(s4), "N=%d · Split %.0f Hz", effFft,
                          values[PL_PARAM_MULTIRES_SPLIT_HZ]);
        }
        else if (motor == 2)
            std::snprintf(s4, sizeof(s4), "Window %.0f ms",
                          values[PL_PARAM_PSYNC_WINDOW_MS]);
        else if (motor == 0)
        {
            const int f = static_cast<int>(values[PL_PARAM_FFT_SIZE] + 0.5f);
            const int baseFft = 1024 << (f < 0 ? 0 : (f > 3 ? 3 : f));
            const int effFft = pl_poly_engine_effective_fft_size(baseFft, sr);
            std::snprintf(s4, sizeof(s4), "N=%d · OS %dx", effFft,
                          (values[PL_PARAM_OVERSAMPLING] > 0.5f) ? 8 : 4);
        }
        else
            std::snprintf(s4, sizeof(s4), "Time-domain");
    }

    {
        const int fm = static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
        const char* mode = choiceLabel(PL_PARAM_FORMANT_MODE);
        std::snprintf(v5, sizeof(v5), "%s", mode);
        if (fm == 0)
            std::snprintf(s5, sizeof(s5), "Bypassed");
        else
        {
            const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
            const char* model = (motor == 0) ? "Cepstrum"
                                             : choiceLabel(PL_PARAM_FORMANT_MODEL);
            std::snprintf(s5, sizeof(s5), "Lock %d%% · Depth %d%% · %s",
                          static_cast<int>(values[PL_PARAM_FORMANT_SHIFT] + 0.5f),
                          static_cast<int>(values[PL_PARAM_FORMANT_MIX] + 0.5f), model);
        }
    }

    {
        const double wet = values[PL_PARAM_DRY_WET];
        std::snprintf(v6, sizeof(v6), "%.1f%% Wet", wet);
        std::snprintf(s6, sizeof(s6), "%s · Spread %.0f%%",
                      choiceLabel(PL_PARAM_VOICE_MIX), values[PL_PARAM_SPREAD]);
    }

    const char* vals[7] = { v0, v1, v2, v3, v4, v5, v6 };
    const char* subs[7] = { s0, s1, s2, s3, s4, s5, s6 };

    for (int i = 0; i < 7; ++i)
    {
        const ImVec2 pmin(origin.x + static_cast<float>(i) * (cardW + gap),
                          origin.y);
        const ImVec2 pmax(pmin.x + cardW, pmin.y + cardH);
        const bool active = (chainActive_ == i);
        const ImU32 accent = (i == 2 && chain3Overflow) ? t.amber : colors[i];
        dl->AddRectFilled(pmin, pmax, active ? t.bgElevated : t.bgPanel, 3.0f);
        dl->AddRect(pmin, pmax, (active || accent != colors[i]) ? accent : t.border, 3.0f, 0, 1.0f);
        if (active)
            dl->AddRectFilled(ImVec2(pmin.x, pmin.y), ImVec2(pmax.x, pmin.y + 2.0f), accent);

        const bool hasToggle = (i == 1 || i == 3 || i == 5);
        const ImVec2 togSize(42.0f, 18.0f);
        const ImVec2 togMin(pmax.x - 10.0f - togSize.x, pmin.y + 8.0f);

        /* WP-114: Card 0 carries a compact Freeze state badge while active. */
        const bool freezeBadge = (i == 0) && haveUi_
            && (ui_.freezeState != PL_FREEZE_STATE_LIVE);
        const char* freezeBadgeTxt =
            (ui_.freezeState == PL_FREEZE_STATE_RECORDING) ? "REC" : "FROZEN";
        const ImU32 freezeBadgeCol =
            (ui_.freezeState == PL_FREEZE_STATE_RECORDING) ? t.amber : t.cyan;
        const float freezeBadgeW = freezeBadge
            ? textWidth(freezeBadgeTxt, 9.0f, monoFont()) + 10.0f : 0.0f;
        const ImVec2 freezeBadgeMin(pmax.x - 10.0f - freezeBadgeW,
                                    pmin.y + 8.0f);

        /* Uniform inner padding; the right inset keeps text clear of the
         * border and, for cards 1/3/5, of the toggle badge. */
        const float clipRight = hasToggle ? (togMin.x - 6.0f)
            : (freezeBadge ? (freezeBadgeMin.x - 4.0f) : (pmax.x - 10.0f));
        dl->PushClipRect(ImVec2(pmin.x + 2.0f, pmin.y + 2.0f),
                         ImVec2(clipRight, pmax.y - 4.0f), true);
        led(dl, ImVec2(pmin.x + 13.0f, pmin.y + 14.0f), 2.8f, accent, true);
        text(dl, ImVec2(pmin.x + 21.0f, pmin.y + 8.0f), t.textSecond,
             compactChain ? titlesShort[i] : titles[i], 10.0f);

        text(dl, ImVec2(pmin.x + 10.0f, pmin.y + 27.0f), accent, vals[i], 11.0f, monoFont());
        if (!compactChain)
            text(dl, ImVec2(pmin.x + 10.0f, pmin.y + 46.0f), t.textMuted, subs[i],
                 9.0f, monoFont());
        dl->PopClipRect();
        if (freezeBadge)
            badge(dl, freezeBadgeMin, freezeBadgeTxt, freezeBadgeCol,
                  ac(freezeBadgeCol, 0.16f), ac(freezeBadgeCol, 0.55f), 16.0f);
        const bool overToggle = hasToggle
            && ImGui::IsMouseHoveringRect(togMin,
                   ImVec2(togMin.x + togSize.x, togMin.y + togSize.y));

        ImGui::PushID(i);

        /* If the pointer is over the quick toggle, do not submit the card
         * button on the press frame. Otherwise the full-card InvisibleButton
         * becomes the active item and the toggle never receives the click. */
        bool hovered = false;
        bool cardClicked = false;
        if (!(overToggle && ImGui::IsMouseClicked(ImGuiMouseButton_Left)))
        {
            ImGui::SetCursorScreenPos(pmin);
            ImGui::InvisibleButton("##card", ImVec2(cardW, cardH));
            hovered = ImGui::IsItemHovered();
            cardClicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
        }
        if (hovered && !active)
            dl->AddRect(pmin, pmax, t.borderStrong, 3.0f, 0, 1.0f);
        if (i == 2 && chain3Overflow && hovered) {
            ImGui::SetTooltip("Incoming notes exceed Max Voices (%d) — increase Max Voices "
                              "to avoid voice stealing",
                              chain3MaxV);
        }

        bool toggleClicked = false;
        if (i == 1)
        {
            const bool on = values[PL_PARAM_BEATBOX_BYPASS] > 0.5f;
            toggleClicked = segButton(dl, "##bbTog", togMin, togSize,
                on ? "ON" : "OFF", on, theme().amber);
            if (toggleClicked)
                commitParamValue(PL_PARAM_BEATBOX_BYPASS,
                                 on ? 0.0f : 1.0f);
        }
        else if (i == 3)
        {
            const bool on = values[PL_PARAM_HUMANIZE_AMOUNT] > 0.5f;
            toggleClicked = segButton(dl, "##humTog", togMin, togSize,
                on ? "ON" : "OFF", on, theme().amber);
            if (toggleClicked)
            {
                if (on)
                    commitParamValue(PL_PARAM_HUMANIZE_AMOUNT, 0.0f);
                else
                    commitParamValue(PL_PARAM_HUMANIZE_AMOUNT,
                                     (humanizeLastNonZero_ > 0.5f)
                                         ? humanizeLastNonZero_ : 50.0f);
            }
        }
        else if (i == 5)
        {
            const bool on = values[PL_PARAM_FORMANT_MODE] > 0.5f;
            toggleClicked = segButton(dl, "##fmTog", togMin, togSize,
                on ? "ON" : "OFF", on, theme().violet);
            if (toggleClicked)
                commitParamValue(PL_PARAM_FORMANT_MODE, on ? 0.0f : 1.0f);
        }
        ImGui::PopID();

        if (cardClicked && !toggleClicked)
        {
            const int srcNow =
                static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
            const bool harmonyMode = (srcNow == 4 || srcNow == 5
                                      || srcNow == PL_SRC_FIXED_STACK);
            deckTab_ = (i == 2 && harmonyMode) ? DeckHarmony : targets[i];
            chainActive_ = i;
            deckCollapsed_ = false;
        }
    }

    if (scrollStrip)
        ImGui::EndChild();
}

// ---------------------------------------------------------------------------
// Quick bar
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawQuickBar(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgPanel, t.border,
          3.0f, 1.0f);

    const float kPadX = kBandPadX;
    const float kSepPad = 12.0f;
    const float avail = size.x - 2.0f * kPadX - 6.0f * (2.0f * kSepPad);
    const bool narrow = size.x < 950.0f;
    float x = pos.x + kPadX;
    const float y = pos.y + 10.0f;
    const float ctrlY = pos.y + 34.0f;
    const float ctrlH = 28.0f;
    const float labelSize = narrow ? 10.5f : 11.0f;

    auto sep = [&]() {
        const float sx = x + kSepPad;
        dl->AddLine(ImVec2(sx, pos.y + 10.0f), ImVec2(sx, pos.y + size.y - 10.0f),
                    t.border, 1.0f);
        x += 2.0f * kSepPad;
    };

    auto labelWithHelp = [&](const char* label, const char* id, int helpParam,
                             const char* titleOverride) {
        text(dl, ImVec2(x, y), t.textSecond, label, labelSize);
        const float lw = textWidth(label, labelSize);
        const PL_ParamDesc* hd = pl_params_at(helpParam);
        const RichHelpText rh = paramHelpText(helpParam);
        char meta[192];
        buildParamMeta(helpParam, false, meta, sizeof(meta));
        helpDotRich(id, ImVec2(x + lw + 4.0f, y - 1.0f),
                    (titleOverride != nullptr) ? titleOverride
                                               : ((hd != nullptr) ? hd->label : ""),
                    rh.summary, rh.detail, meta, t.cyan);
    };

    /* Pitch Mode: dropdown straight from the descriptor (Free, Sidechain,
     * MIDI Mono, MIDI Poly, Scale). Matches the neighbouring engine/beatbox
     * combos and scales cleanly to a future MIDI Chord entry. */
    {
        const float w = avail * 0.16f;
        labelWithHelp("PITCH MODE", "qbHelpSource", PL_PARAM_PITCH_SOURCE,
                      nullptr);
        const PL_ParamDesc* d = pl_params_at(PL_PARAM_PITCH_SOURCE);
        int cur = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        if (d != nullptr)
        {
            if (cur < 0) cur = 0;
            if (cur >= d->nChoices) cur = d->nChoices - 1;
            ImGui::SetCursorScreenPos(ImVec2(x, ctrlY));
            ImGui::SetNextItemWidth(w);
            if (ImGui::Combo("##qbSource", &cur, d->choices, d->nChoices))
                commitParamValue(PL_PARAM_PITCH_SOURCE,
                                 static_cast<float>(cur));
        }
        x += w;
    }
    sep();

    /* Pitch / Offset knob with readout beside it. */
    {
        const float w = avail * 0.15f;
        const int src = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        labelWithHelp((src == 0) ? "PITCH" : "OFFSET", "qbHelpPitch",
                      PL_PARAM_PITCH_SEMITONES, nullptr);
        float v = values[PL_PARAM_PITCH_SEMITONES];
        char val[24];
        std::snprintf(val, sizeof(val), narrow ? "%+.2f" : "%+.2f st", v);
        const float r = clampf(w * 0.16f, 15.0f, 18.0f);
        const float cy = ctrlY + ctrlH * 0.5f;
        bool began = false, ended = false;
        const bool kc = knob("qbPitch", ImVec2(x + r + 2.0f, cy), r, &v,
                             -24.0f, 24.0f, 0.01f, 0.0f, true, t.cyan,
                             nullptr, nullptr, true, &began, &ended, 1.0f);
        text(dl, ImVec2(x + 2.0f * r + 8.0f, cy - 7.0f), t.text, val, 10.5f,
             monoFont());
        if (began)
            beginParamEdit(PL_PARAM_PITCH_SEMITONES);
        if (kc)
            setParamValue(PL_PARAM_PITCH_SEMITONES, v);
        if (ended)
            endParamEdit(PL_PARAM_PITCH_SEMITONES);
        x += w;
    }
    sep();

    /* WP-114b: Audio Freeze uses the unified Hold-to-Sample interaction:
     * press+hold samples, release commits/loops; a quick tap clears a frozen
     * loop or is a no-op while live. */
    {
        const float w = avail * 0.13f;
        labelWithHelp("FREEZE", "qbHelpFreeze", PL_PARAM_FREEZE_ACTIVE, nullptr);
        const int st = haveUi_ ? ui_.freezeState : PL_FREEZE_STATE_LIVE;

        const ImVec2 bmin(x, ctrlY);
        const ImVec2 bsz(w, ctrlH);
        ImGui::SetCursorScreenPos(bmin);
        ImGui::InvisibleButton("##qbFreeze", bsz);
        const bool hovered = ImGui::IsItemHovered();
        const bool held = ImGui::IsItemActive();
        freezeHoldFrame_ = freezeHoldFrame_ || held;

        char label[24];
        ImU32 col = t.textSecond;
        ImU32 border = t.border;
        ImU32 bg = t.bgInput;
        if (st == PL_FREEZE_STATE_RECORDING || (held && st == PL_FREEZE_STATE_LIVE))
        {
            std::snprintf(label, sizeof(label), "REC %.1fs",
                          (st == PL_FREEZE_STATE_RECORDING && haveUi_)
                              ? ui_.freezeLoopSec : 0.0f);
            col = t.amber;
            border = ac(t.amber, 0.85f);
            bg = ac(t.amber, 0.16f);
        }
        else if (st == PL_FREEZE_STATE_FROZEN)
        {
            std::snprintf(label, sizeof(label), "FROZEN");
            col = t.cyan;
            border = ac(t.cyan, 0.90f);
            bg = ac(t.cyan, 0.15f);
        }
        else
        {
            std::snprintf(label, sizeof(label), "FREEZE");
            col = held ? t.amber : t.textSecond;
        }

        if (hovered)
            border = t.cyan;
        if (held)
            border = t.amber;
        if (st == PL_FREEZE_STATE_RECORDING)
        {
            const float pulse = 0.62f + 0.38f * static_cast<float>(
                0.5 + 0.5 * std::sin(nowSeconds() * 18.0));
            border = ac(t.amber, pulse);
            bg = ac(t.amber, 0.10f + 0.12f * pulse);
        }
        panel(dl, bmin, ImVec2(bmin.x + bsz.x, bmin.y + bsz.y), bg, border,
              3.0f, 1.0f);
        float fs = 9.8f;
        float tw = textWidth(label, fs, monoFont());
        while (tw > w - 6.0f && fs > 7.5f)
        {
            fs -= 0.4f;
            tw = textWidth(label, fs, monoFont());
        }
        text(dl, ImVec2(bmin.x + (w - tw) * 0.5f,
                        bmin.y + (ctrlH - fs * 1.28f) * 0.5f),
             col, label, fs, monoFont());

        if (hovered)
        {
            ImGui::SetTooltip("%s", (st == PL_FREEZE_STATE_FROZEN)
                ? "Hold to re-sample; quick tap clears the frozen loop"
                : ((st == PL_FREEZE_STATE_RECORDING)
                    ? "Sampling... release after 180 ms to commit the loop"
                    : "Hold >= 180 ms to sample; release to freeze"));
        }
        x += w;
    }
    sep();

    /* Engine motor. */
    {
        const float w = avail * 0.14f;
        labelWithHelp(narrow ? "ENGINE" : "PITCH ENGINE", "qbHelpEngine",
                      PL_PARAM_ENGINE_MOTOR, nullptr);
        const PL_ParamDesc* d = pl_params_at(PL_PARAM_ENGINE_MOTOR);
        int cur = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
        ImGui::SetCursorScreenPos(ImVec2(x, ctrlY));
        ImGui::SetNextItemWidth(w);
        if (d != nullptr && ImGui::Combo("##qbEngine", &cur, d->choices,
                                         d->nChoices))
            commitParamValue(PL_PARAM_ENGINE_MOTOR,
                             static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Formant: three equal cells filling the column. */
    {
        const float w = avail * 0.15f;
        labelWithHelp("FORMANT", "qbHelpFormant", PL_PARAM_FORMANT_MODE,
                      nullptr);
        if (!narrow)
        {
            const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
            const char* model = (motor == 0) ? "Cepstrum"
                                             : choiceLabel(PL_PARAM_FORMANT_MODEL);
            textRight(dl, ImVec2(x + w, y), t.violet, model, 9.5f, monoFont());
        }
        int cur = static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
        if (cur < 0) cur = 0;
        if (cur > 2) cur = 2;
        static const char* const qbFormant[3] = { "Off", "Pres.", "Flat." };
        if (segmented("qbFormant", ImVec2(x, ctrlY),
                      ImVec2(w, ctrlH), qbFormant, 3, &cur, t.violet))
            commitParamValue(PL_PARAM_FORMANT_MODE,
                             static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Beatbox bypass. */
    {
        const float w = avail * 0.12f;
        labelWithHelp(narrow ? "BEATBOX" : "BEATBOX BYPASS", "qbHelpBeatbox",
                      PL_PARAM_BEATBOX_BYPASS, nullptr);
        const PL_ParamDesc* d = pl_params_at(PL_PARAM_BEATBOX_BYPASS);
        int cur = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
        ImGui::SetCursorScreenPos(ImVec2(x, ctrlY));
        ImGui::SetNextItemWidth(w);
        if (d != nullptr && ImGui::Combo("##qbBeatbox", &cur, d->choices,
                                         d->nChoices))
            commitParamValue(PL_PARAM_BEATBOX_BYPASS,
                             static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Dry/Wet knob with readout beside it. */
    {
        const float w = avail * 0.15f;
        labelWithHelp("DRY/WET", "qbHelpDryWet", PL_PARAM_DRY_WET, nullptr);
        float v = values[PL_PARAM_DRY_WET];
        char val[24];
        std::snprintf(val, sizeof(val), "%.1f %%", v);
        const float r = clampf(w * 0.16f, 15.0f, 18.0f);
        const float cy = ctrlY + ctrlH * 0.5f;
        bool began = false, ended = false;
        const bool kc = knob("qbDryWet", ImVec2(x + r + 2.0f, cy), r, &v,
                             0.0f, 100.0f, 0.1f, 100.0f, false, t.emerald,
                             nullptr, nullptr, true, &began, &ended);
        text(dl, ImVec2(x + 2.0f * r + 8.0f, cy - 7.0f), t.text, val, 10.5f,
             monoFont());
        if (began)
            beginParamEdit(PL_PARAM_DRY_WET);
        if (kc)
            setParamValue(PL_PARAM_DRY_WET, v);
        if (ended)
            endParamEdit(PL_PARAM_DRY_WET);
        x += w;
    }
}

// ---------------------------------------------------------------------------
// Deck
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawDeck(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgPanel, t.border,
          3.0f, 1.0f);

    static const char* const tabs[DeckCount] = {
        "Engine", "Formant & Beatbox", "Harmony", "Humanize", "Voices & Mix",
        "MIDI & Expr", "Detection", "Freeze & Env"
    };
    static const char* const tabsShort[DeckCount] = {
        "Engine", "Formant", "Harmony", "Human.", "Voices", "MIDI", "Detect",
        "Freeze"
    };
    const bool narrow = size.x < 980.0f;

    float x = pos.x + kBandPadX;
    const float ty = pos.y + 8.0f;
    ImGui::PushID("deckTabs");
    for (int i = 0; i < DeckCount; ++i)
    {
        const char* const label = narrow ? tabsShort[i] : tabs[i];
        const float w = textWidth(label, narrow ? 10.0f : 11.0f)
                      + (narrow ? 12.0f : 18.0f);
        ImGui::PushID(i);
        /* Active tab click toggles the deck; a different tab re-opens it. */
        if (segButton(dl, "##dt", ImVec2(x, ty), ImVec2(w, 26.0f), label,
                      deckTab_ == i,
                      (deckCollapsed_ && deckTab_ == i) ? ac(t.cyan, 0.55f)
                                                        : t.cyan))
        {
            if (deckTab_ == i)
                deckCollapsed_ = !deckCollapsed_;
            else
            {
                deckTab_ = i;
                deckCollapsed_ = false;
            }
            helpTab_ = i;
        }
        ImGui::PopID();
        x += w + 2.0f;
    }
    ImGui::PopID();

    /* Right-aligned utility buttons: collapse chevron, matrix, help. */
    {
        char help[64];
        if (narrow)
            std::snprintf(help, sizeof(help), "? Help");
        else
            std::snprintf(help, sizeof(help), "? Help: %s", tabName(deckTab_));
        char matrixLabel[64];
        if (narrow)
            std::snprintf(matrixLabel, sizeof(matrixLabel), "Params (%d)",
                          PL_PARAM_COUNT);
        else
            std::snprintf(matrixLabel, sizeof(matrixLabel),
                          "   Parameter Matrix (%d)", PL_PARAM_COUNT);
        const float iconW = narrow ? 0.0f : 18.0f;
        const float hw = textWidth(help, 10.5f) + 16.0f;
        const float mw = textWidth(matrixLabel, 10.5f, monoFont()) + 16.0f
                       + iconW;

        ImGui::PushID("deckUtils");

        /* Dedicated collapse/expand button with a vector chevron. */
        {
            const ImVec2 cmin(pos.x + size.x - kBandPadX - 28.0f, ty);
            const ImVec2 csz(28.0f, 26.0f);
            ImGui::SetCursorScreenPos(cmin);
            ImGui::InvisibleButton("##deckCollapse", csz);
            const bool chevHover = ImGui::IsItemHovered();
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
                deckCollapsed_ = !deckCollapsed_;
            if (chevHover)
                ImGui::SetTooltip("%s", deckCollapsed_
                                            ? "Expand parameter deck"
                                            : "Collapse parameter deck");

            const ImVec2 cmax(cmin.x + csz.x, cmin.y + csz.y);
            panel(dl, cmin, cmax, chevHover ? t.bgHover : t.bgInput,
                  chevHover ? t.borderStrong : t.border, 2.0f, 1.0f);
            const float cx = cmin.x + csz.x * 0.5f;
            const float cy = cmin.y + csz.y * 0.5f;
            const ImU32 cc = chevHover ? t.cyan : t.textSecond;
            if (deckCollapsed_)
            {
                dl->AddLine(ImVec2(cx - 4.5f, cy + 3.0f),
                            ImVec2(cx, cy - 3.0f), cc, 1.8f);
                dl->AddLine(ImVec2(cx, cy - 3.0f),
                            ImVec2(cx + 4.5f, cy + 3.0f), cc, 1.8f);
            }
            else
            {
                dl->AddLine(ImVec2(cx - 4.5f, cy - 3.0f),
                            ImVec2(cx, cy + 3.0f), cc, 1.8f);
                dl->AddLine(ImVec2(cx, cy + 3.0f),
                            ImVec2(cx + 4.5f, cy - 3.0f), cc, 1.8f);
            }
        }

        float bx = pos.x + size.x - kBandPadX - 28.0f - 6.0f - mw;
        if (segButton(dl, "##matrix", ImVec2(bx, ty), ImVec2(mw, 26.0f),
                      matrixLabel, false, t.cyan))
        {
            matrixOpen_ = true;
            matrixJustOpened_ = true;
        }
        if (!narrow)
        {
            const float ix = bx + 8.0f;
            const float iy = ty + 13.0f;
            for (int l = -1; l <= 1; ++l)
                dl->AddLine(ImVec2(ix, iy + l * 4.0f),
                            ImVec2(ix + 10.0f, iy + l * 4.0f),
                            t.textSecond, 1.2f);
        }
        bx -= hw + 6.0f;
        if (segButton(dl, "##help", ImVec2(bx, ty), ImVec2(hw, 26.0f), help,
                      false, t.cyan))
        {
            helpTab_ = deckTab_;
            helpOpen_ = true;
            helpJustOpened_ = true;
        }
        ImGui::PopID();
    }

    /* Collapsed: only the tab strip stays, the stage already took the room. */
    if (deckCollapsed_)
        return;

    /* Subtle divider under the deck tab strip. */
    dl->AddLine(ImVec2(pos.x + 1.0f, pos.y + 41.0f),
                ImVec2(pos.x + size.x - 1.0f, pos.y + 41.0f),
                ac(t.border, 0.7f), 1.0f);

    const ImVec2 content(pos.x + kBandPadX, pos.y + 50.0f);
    const ImVec2 csize(size.x - 2.0f * kBandPadX, size.y - 62.0f);
    if (csize.y < 30.0f)
        return;

    switch (deckTab_)
    {
    case DeckEngine:    drawDeckEngine(content, csize);    break;
    case DeckFormant:   drawDeckFormant(content, csize);   break;
    case DeckHarmony:   drawDeckHarmony(content, csize);   break;
    case DeckHumanize:  drawDeckHumanize(content, csize);  break;
    case DeckVoices:    drawDeckVoices(content, csize);    break;
    case DeckMidi:      drawDeckMidi(content, csize);      break;
    case DeckDetection: drawDeckDetection(content, csize); break;
    case DeckFreeze:    drawDeckFreeze(content, csize);    break;
    default: break;
    }
}

// ---------------------------------------------------------------------------
// WP-120: offline-bounce status overlay
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawOfflineBounceOverlay(ImVec2 win)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    /* Fullscreen translucent backdrop. */
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), win, ac(t.bgOuter, 0.74f));

    const float cardW = std::min(400.0f, win.x - 40.0f);
    const float cardH = 132.0f;
    const ImVec2 cardMin((win.x - cardW) * 0.5f, (win.y - cardH) * 0.5f);
    const ImVec2 cardMax(cardMin.x + cardW, cardMin.y + cardH);

    panel(dl, cardMin, cardMax, t.bgPanel, ac(t.amber, 0.65f), 6.0f, 1.5f);

    /* Top status badge. */
    badge(dl, ImVec2(cardMin.x + 20.0f, cardMin.y + 16.0f), "OFFLINE BOUNCE", t.amber,
          ac(t.amber, 0.16f), ac(t.amber, 0.55f), 18.0f);

    text(dl, ImVec2(cardMin.x + 20.0f, cardMin.y + 44.0f), t.text,
         "Rendering Faster Than Real Time", 14.0f, uiFont());
    text(dl, ImVec2(cardMin.x + 20.0f, cardMin.y + 68.0f), t.textSecond,
         "UI controls & 60 Hz analyzers paused - DSP audio is unaffected.", 11.0f, uiFont());

    /* Subtle animated indeterminate progress bar. */
    const float trackX = cardMin.x + 20.0f;
    const float trackW = cardMax.x - 20.0f - trackX;
    const float trackY = cardMax.y - 24.0f;
    const float trackH = 5.0f;
    dl->AddRectFilled(ImVec2(trackX, trackY), ImVec2(trackX + trackW, trackY + trackH),
                      t.bgElevated, 2.5f);
    const float segW = trackW * 0.28f;
    const float phase = 0.5f + 0.5f * static_cast<float>(std::sin(nowSeconds() * 3.5));
    const float segX = trackX + phase * (trackW - segW);
    dl->AddRectFilled(ImVec2(segX, trackY), ImVec2(segX + segW, trackY + trackH),
                      ac(t.amber, 0.85f), 2.5f);
}

END_NAMESPACE_DISTRHO
