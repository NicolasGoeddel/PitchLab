/*
 * PitchLab - DPF Lab UI deck drawer: Audio Freeze / Vocal Synth & ADSR.
 *
 * WP-114 / WP-114b: dedicated deck tab appended at index 7 so saved deck tabs
 * 0..6 remain valid. The left card is a zero-scroll, custom Hold-to-Sample
 * layout (waveform preview, combined hold/clear/mode row, % crossfade row and
 * two compact toggles). The right card draws a strictly millisecond-axial ADSR
 * preview. All host bindings read the parameter descriptor.
 */
#include "PitchLabDpfUI.hpp"
#include "PitchLabDpfUIInternal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "imgui.h"
#include "imgui_internal.h"

#include "DpfUiStyle.hpp"
#include "pl_freeze.h"
#include "pl_params.h"

START_NAMESPACE_DISTRHO
using namespace pldpf;
using namespace pldpf::ui_detail;

namespace {
constexpr float kFreezeRowHNormal = 24.0f;
constexpr float kFreezeRowHCompact = 22.0f;
}

void PitchLabDpfUI::drawDeckFreeze(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;
    const float w1 = (size.x - gap) * 0.5f;
    const float w2 = size.x - w1 - gap;
    const ImVec2 p2(pos.x + w1 + gap, pos.y);
    const bool compact = (size.y < 230.0f);

    const int st = haveUi_ ? ui_.freezeState : PL_FREEZE_STATE_LIVE;
    const ImU32 stCol = (st == PL_FREEZE_STATE_RECORDING) ? t.amber
                      : ((st == PL_FREEZE_STATE_FROZEN) ? t.cyan
                                                        : t.textSecond);
    char stateBadge[40];
    if (st == PL_FREEZE_STATE_RECORDING)
        std::snprintf(stateBadge, sizeof(stateBadge), "REC %.1f s",
                      haveUi_ ? ui_.freezeLoopSec : 0.0f);
    else if (st == PL_FREEZE_STATE_FROZEN)
        std::snprintf(stateBadge, sizeof(stateBadge), "FROZEN %.1f s",
                      haveUi_ ? ui_.freezeLoopSec : 0.0f);
    else
        std::snprintf(stateBadge, sizeof(stateBadge), "LIVE");

    /* -------- Left card: capture, loop, crossfade and toggles ---------- */
    if (beginCard("##frA", pos, ImVec2(w1, size.y),
                  "Audio Freeze / Vocal Synth", t.cyan, stateBadge, stCol))
    {
        static const int kFreezeActionParams[] = {
            PL_PARAM_FREEZE_ACTIVE, PL_PARAM_FREEZE_MODE
        };
        static const int kFreezeXfadeParams[] = {
            PL_PARAM_FREEZE_XFADE_PCT
        };
        static const int kFreezeToggleParams[] = {
            PL_PARAM_FREEZE_AUTO_LEVEL, PL_PARAM_FREEZE_PITCH_FOLLOW
        };

        const PL_ParamDesc* const actionDesc =
            pl_params_at(kFreezeActionParams[0]);
        const PL_ParamDesc* const modeDesc =
            pl_params_at(kFreezeActionParams[1]);
        const PL_ParamDesc* const xfadeDesc =
            pl_params_at(kFreezeXfadeParams[0]);
        const PL_ParamDesc* const autoDesc =
            pl_params_at(kFreezeToggleParams[0]);
        const PL_ParamDesc* const followDesc =
            pl_params_at(kFreezeToggleParams[1]);

        const float cw = cardContentWidth();
        ImDrawList* dl = ImGui::GetWindowDrawList();

        /* ---- 128-bin waveform preview with moving cursor(s) ---------- */
        {
            const ImVec2 rp = ImGui::GetCursorScreenPos();
            const float waveH = compact ? 48.0f : 64.0f;
            const ImVec2 cmin(rp.x, rp.y);
            const ImVec2 cmax(rp.x + cw, rp.y + waveH);
            panel(dl, cmin, cmax, t.bgInput, t.border, 3.0f, 1.0f);

            const float left = cmin.x + 4.0f;
            const float right = cmax.x - 4.0f;
            const float top = cmin.y + 4.0f;
            const float bot = cmax.y - 4.0f;
            const float mid = 0.5f * (top + bot);
            const float amp = 0.5f * (bot - top);
            const float waveW = std::max(1.0f, right - left);

            dl->AddLine(ImVec2(left, mid), ImVec2(right, mid),
                        ac(t.border, 0.65f), 1.0f);

            if (haveUi_ && st != PL_FREEZE_STATE_LIVE) {
                const ImU32 waveCol = (st == PL_FREEZE_STATE_RECORDING)
                    ? t.amber : t.cyan;
                const float barW = waveW / static_cast<float>(
                    PL_FREEZE_WAVE_BINS);
                for (int i = 0; i < PL_FREEZE_WAVE_BINS; ++i)
                {
                    float mn = clampf(ui_.freezeWaveMin[i], -1.0f, 1.0f);
                    float mx = clampf(ui_.freezeWaveMax[i], -1.0f, 1.0f);
                    if (mx < mn)
                        std::swap(mn, mx);
                    if (mn == 0.0f && mx == 0.0f)
                        continue;
                    const float x0 = left + static_cast<float>(i) * barW;
                    const float x1 = std::max(x0 + 1.0f,
                                              x0 + barW - 0.6f);
                    float y0 = mid - mx * amp;
                    float y1 = mid - mn * amp;
                    if (y1 - y0 < 1.0f)
                    {
                        y0 -= 0.5f;
                        y1 += 0.5f;
                    }
                    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1),
                                      ac(waveCol, 0.86f));
                }

                if (st == PL_FREEZE_STATE_FROZEN)
                {
                    const float loopSec = ui_.freezeLoopSec;
                    const float xfSec = ui_.freezeXfadeEffMs * 0.001f;
                    const int mode = static_cast<int>(
                        values[PL_PARAM_FREEZE_MODE] + 0.5f);
                    if (loopSec > 1.0e-4f && xfSec > 0.0f)
                    {
                        const float frac = clampf(xfSec / loopSec, 0.0f, 1.0f);
                        if (mode == PL_FREEZE_MODE_PHASE_LOOP)
                        {
                            const float zx = right - waveW * frac;
                            dl->AddRectFilled(
                                ImVec2(zx, top), ImVec2(right, bot),
                                ac(t.cyan, 0.07f));
                        }
                        else if (mode == PL_FREEZE_MODE_PING_PONG)
                        {
                            const float zx = waveW * frac;
                            dl->AddRectFilled(
                                ImVec2(left, top), ImVec2(left + zx, bot),
                                ac(t.cyan, 0.07f));
                            dl->AddRectFilled(
                                ImVec2(right - zx, top), ImVec2(right, bot),
                                ac(t.cyan, 0.07f));
                        }
                        else
                        {
                            const float span = clampf(2.0f * frac,
                                                      0.02f, 1.0f);
                            const float cpos = clampf(ui_.freezePlayPos01,
                                                      0.0f, 1.0f);
                            const float x0 = clampf(cpos - 0.5f * span,
                                                    0.0f, 1.0f);
                            const float x1 = clampf(cpos + 0.5f * span,
                                                    0.0f, 1.0f);
                            dl->AddRectFilled(
                                ImVec2(left + waveW * x0, top),
                                ImVec2(left + waveW * x1, bot),
                                ac(t.cyan, 0.06f));
                        }
                    }
                }
            }

            /* Moving playhead cursor(s). */
            if (haveUi_)
            {
                float p1 = ui_.freezePlayPos01;
                if (st == PL_FREEZE_STATE_RECORDING)
                    p1 = clampf(ui_.freezeLoopSec
                                / static_cast<float>(PL_FREEZE_MAX_SEC),
                                0.0f, 1.0f);
                p1 = clampf(p1, 0.0f, 1.0f);
                if (st != PL_FREEZE_STATE_LIVE)
                {
                    const float x = left + waveW * p1;
                    dl->AddLine(ImVec2(x, top), ImVec2(x, bot),
                                ac(stCol, 0.95f), 1.5f);
                    if (st == PL_FREEZE_STATE_FROZEN
                        && static_cast<int>(values[PL_PARAM_FREEZE_MODE]
                                            + 0.5f)
                               == PL_FREEZE_MODE_SMOOTH_PAD
                        && ui_.freezePlayPos2 >= 0.0f)
                    {
                        const float x2 = left + waveW
                            * clampf(ui_.freezePlayPos2, 0.0f, 1.0f);
                        dl->AddLine(ImVec2(x2, top), ImVec2(x2, bot),
                                    ac(t.cyan, 0.48f), 1.0f);
                    }
                }
            }

            /* State overlay top-left + gain top-right (never stale). */
            {
                char ov[64];
                const float fs = compact ? 8.3f : 9.2f;
                if (st == PL_FREEZE_STATE_RECORDING)
                {
                    std::snprintf(ov, sizeof(ov), "SAMPLING %.1f s",
                                  haveUi_ ? ui_.freezeLoopSec : 0.0f);
                }
                else if (st == PL_FREEZE_STATE_FROZEN)
                {
                    const float f0 = haveUi_ ? ui_.freezeCapturedF0 : 0.0f;
                    if (f0 > 20.0f && f0 < 4000.0f)
                    {
                        const int note = static_cast<int>(
                            std::lround(hzToMidi(f0, 440.0)));
                        char nm[8];
                        noteName(note, nm, sizeof(nm));
                        std::snprintf(ov, sizeof(ov), "FROZEN %.2f s \xc2\xb7 %s",
                                      haveUi_ ? ui_.freezeLoopSec : 0.0f, nm);
                    }
                    else
                    {
                        std::snprintf(ov, sizeof(ov), "FROZEN %.2f s",
                                      haveUi_ ? ui_.freezeLoopSec : 0.0f);
                    }
                }
                else
                {
                    std::snprintf(ov, sizeof(ov), "LIVE THRU");
                }
                text(dl, ImVec2(cmin.x + 7.0f, cmin.y + 4.0f),
                     stCol, ov, fs, monoFont());

                if (st == PL_FREEZE_STATE_FROZEN && haveUi_)
                {
                    const bool autoOn =
                        values[PL_PARAM_FREEZE_AUTO_LEVEL] > 0.5f;
                    const float gain = std::max(ui_.freezeNormGain, 1.0e-5f);
                    char gtxt[40];
                    std::snprintf(gtxt, sizeof(gtxt), "%s %+.1f dB",
                                  autoOn ? "Auto" : "Gain",
                                  linearToDb(gain));
                    textRight(dl, ImVec2(cmax.x - 7.0f, cmin.y + 4.0f),
                              autoOn ? t.emerald : t.textMuted,
                              gtxt, fs - 0.3f, monoFont());
                }
                else
                {
                    textRight(dl, ImVec2(cmax.x - 7.0f, cmin.y + 4.0f),
                              t.textMuted, "0.0 dB", fs - 0.3f, monoFont());
                }
            }

            ImGui::Dummy(ImVec2(cw, waveH + (compact ? 4.0f : 6.0f)));
        }

        const float rowH = compact ? kFreezeRowHCompact : kFreezeRowHNormal;
        const float rowGap = compact ? 4.0f : 6.0f;

        /* ---- Row 1: HOLD TO SAMPLE + × clear + 3-way mode band ------- */
        {
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            const float leftW = cw * 0.34f;
            const float ctrlGap = 8.0f;
            const float clearW = compact ? 18.0f : 20.0f;
            const bool showClear = (st == PL_FREEZE_STATE_FROZEN);
            const float holdW = std::max(48.0f,
                leftW - (showClear ? clearW + 4.0f : 0.0f));
            const ImVec2 hmin(rowPos.x, rowPos.y);
            const ImVec2 hsz(holdW, rowH);

            char holdLabel[32];
            ImU32 holdCol = t.textSecond;
            ImU32 holdBg = t.bgInput;
            ImU32 holdBorder = t.border;
            if (st == PL_FREEZE_STATE_RECORDING)
            {
                std::snprintf(holdLabel, sizeof(holdLabel), "REC %.1fs",
                              haveUi_ ? ui_.freezeLoopSec : 0.0f);
                holdCol = t.amber;
                holdBorder = ac(t.amber, 0.85f);
                holdBg = ac(t.amber, 0.15f);
            }
            else if (st == PL_FREEZE_STATE_FROZEN)
            {
                std::snprintf(holdLabel, sizeof(holdLabel), "FROZEN");
                holdCol = t.cyan;
                holdBorder = ac(t.cyan, 0.85f);
                holdBg = ac(t.cyan, 0.14f);
            }
            else
            {
                std::snprintf(holdLabel, sizeof(holdLabel), "HOLD TO SAMPLE");
            }

            ImGui::SetCursorScreenPos(hmin);
            ImGui::PushID("frHold");
            ImGui::InvisibleButton("##hold", hsz);
            const bool holdHovered = ImGui::IsItemHovered();
            const bool held = ImGui::IsItemActive();
            ImGui::PopID();
            if (holdHovered)
                holdBorder = t.cyan;
            if (held)
                holdBorder = t.amber;

            panel(dl, hmin, ImVec2(hmin.x + hsz.x, hmin.y + hsz.y),
                  holdBg, holdBorder, 3.0f, 1.0f);
            {
                float fs = compact ? 9.0f : 9.6f;
                float tw = textWidth(holdLabel, fs, monoFont());
                while (tw > hsz.x - 5.0f && fs > 7.2f)
                {
                    fs -= 0.4f;
                    tw = textWidth(holdLabel, fs, monoFont());
                }
                text(dl, ImVec2(hmin.x + (hsz.x - tw) * 0.5f,
                                hmin.y + (rowH - fs * 1.28f) * 0.5f),
                     holdCol, holdLabel, fs, monoFont());
            }
            if (plugin != nullptr && held != freezeHoldActive_)
            {
                plugin->uiSetFreezeHold(held);
                freezeHoldActive_ = held;
            }
            if (holdHovered)
            {
                const RichHelpText rh = paramHelpText(kFreezeActionParams[0]);
                ImGui::SetTooltip("Hold >= 180 ms to sample, release to loop. "
                                  "Short tap clears when frozen.\n%s",
                                  (rh.summary != nullptr) ? rh.summary : "");
            }

            if (showClear)
            {
                const ImVec2 cmin2(hmin.x + holdW + 4.0f, rowPos.y);
                const ImVec2 csz(clearW, rowH);
                ImGui::SetCursorScreenPos(cmin2);
                ImGui::PushID("frClear");
                ImGui::InvisibleButton("##clr", csz);
                const bool chov = ImGui::IsItemHovered();
                const bool cclk = ImGui::IsItemClicked(ImGuiMouseButton_Left);
                ImGui::PopID();
                panel(dl, cmin2,
                      ImVec2(cmin2.x + csz.x, cmin2.y + csz.y),
                      chov ? t.bgHover : t.bgInput,
                      chov ? t.cyan : t.border, 3.0f, 1.0f);
                const float cx = cmin2.x + csz.x * 0.5f;
                const float cy = cmin2.y + csz.y * 0.5f;
                const ImU32 xc = chov ? t.text : t.textSecond;
                dl->AddLine(ImVec2(cx - 3.5f, cy - 3.5f),
                            ImVec2(cx + 3.5f, cy + 3.5f), xc, 1.5f);
                dl->AddLine(ImVec2(cx - 3.5f, cy + 3.5f),
                            ImVec2(cx + 3.5f, cy - 3.5f), xc, 1.5f);
                if (cclk && plugin != nullptr)
                    plugin->uiClearFreeze();
                if (chov)
                    ImGui::SetTooltip("Clear frozen loop");
            }

            const float modeX = rowPos.x + leftW + ctrlGap;
            const float modeW = std::max(80.0f, cw - leftW - ctrlGap);
            if (modeDesc != nullptr && modeDesc->choices != nullptr
                && modeDesc->nChoices > 0)
            {
                int cur = static_cast<int>(
                    values[kFreezeActionParams[1]] + 0.5f);
                if (cur < 0) cur = 0;
                if (cur >= modeDesc->nChoices)
                    cur = modeDesc->nChoices - 1;
                if (segmented("frModeSeg", ImVec2(modeX, rowPos.y),
                              ImVec2(modeW, rowH), modeDesc->choices,
                              modeDesc->nChoices, &cur, t.cyan))
                    setParamValue(kFreezeActionParams[1],
                                  static_cast<float>(cur));
            }
            ImGui::SetCursorScreenPos(
                ImVec2(rowPos.x, rowPos.y + rowH + rowGap));
        }

        /* ---- Row 2: Loop Crossfade (% + effective ms) ---------------- */
        {
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            const float labelW = compact ? 94.0f : 122.0f;
            const float valW = compact ? 92.0f : 106.0f;
            const float lg = 6.0f;
            const float controlX = rowPos.x + labelW;
            const float controlW = std::max(48.0f,
                cw - labelW - valW - 2.0f * lg);
            const char* const label = (xfadeDesc != nullptr
                && xfadeDesc->label != nullptr)
                ? xfadeDesc->label : "Loop Crossfade";
            const float labelSize = compact ? 8.9f : 9.8f;
            const float tw = std::min(textWidth(label, labelSize),
                                      labelW - 20.0f);
            dl->PushClipRect(rowPos, ImVec2(rowPos.x + labelW - 18.0f,
                                            rowPos.y + rowH), true);
            text(dl, ImVec2(rowPos.x, rowPos.y + (rowH - 11.0f) * 0.5f),
                 t.textSecond, label, labelSize);
            dl->PopClipRect();
            {
                const RichHelpText rh = paramHelpText(kFreezeXfadeParams[0]);
                char meta[192];
                buildParamMeta(kFreezeXfadeParams[0],
                               isStructural(kFreezeXfadeParams[0]),
                               meta, sizeof(meta));
                helpDotRich("##frXfHelp",
                            ImVec2(rowPos.x + tw + 3.0f,
                                   rowPos.y + (rowH - 18.0f) * 0.5f),
                            (xfadeDesc != nullptr && xfadeDesc->label != nullptr)
                                ? xfadeDesc->label : label,
                            rh.summary, rh.detail, meta, t.cyan);
            }
            {
                float v = clampf(values[kFreezeXfadeParams[0]],
                                 PL_FREEZE_XFADE_PCT_MIN,
                                 PL_FREEZE_XFADE_PCT_MAX);
                ImGui::PushID(kFreezeXfadeParams[0]);
                ImGui::SetCursorScreenPos(ImVec2(controlX, rowPos.y));
                ImGui::SetNextItemWidth(controlW);
                if (ImGui::SliderFloat("##v", &v,
                                       PL_FREEZE_XFADE_PCT_MIN,
                                       PL_FREEZE_XFADE_PCT_MAX, "",
                                       ImGuiSliderFlags_NoInput))
                    setParamValue(kFreezeXfadeParams[0], v);
                ImGui::PopID();
            }
            {
                char txt[48];
                const float pct = values[kFreezeXfadeParams[0]];
                if (st == PL_FREEZE_STATE_FROZEN && haveUi_
                    && ui_.freezeXfadeEffMs > 0.01f)
                    std::snprintf(txt, sizeof(txt), "%.0f %% (%.0f ms)",
                                  pct, ui_.freezeXfadeEffMs);
                else
                    std::snprintf(txt, sizeof(txt), "%.0f %%", pct);
                textRight(dl, ImVec2(rowPos.x + cw,
                                     rowPos.y + (rowH - 11.0f) * 0.5f),
                          t.cyan, txt, compact ? 8.4f : 9.1f, monoFont());
            }
            ImGui::SetCursorScreenPos(
                ImVec2(rowPos.x, rowPos.y + rowH + rowGap));
        }

        /* ---- Row 3: Auto Level + Pitch Follow side-by-side ---------- */
        {
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            const float halfGap = 6.0f;
            const float halfW = std::max(60.0f, (cw - halfGap) * 0.5f);

            auto drawToggle = [&](float x, const char* fallbackLabel,
                                  int paramIndex,
                                  const PL_ParamDesc* desc,
                                  const char* const* items, int count,
                                  int cur, const char* id)
            {
                const float fs = compact ? 8.5f : 9.3f;
                const char* const label = (desc != nullptr
                    && desc->label != nullptr) ? desc->label : fallbackLabel;
                const float tw2 = std::min(textWidth(label, fs),
                                           halfW - 48.0f);
                text(dl, ImVec2(x, rowPos.y + (rowH - fs * 1.25f) * 0.5f),
                     t.textSecond, label, fs);
                const RichHelpText rh = paramHelpText(paramIndex);
                char meta[192];
                buildParamMeta(paramIndex, isStructural(paramIndex),
                               meta, sizeof(meta));
                const float dotX = x + tw2 + 2.0f;
                helpDotRich(id, ImVec2(dotX,
                                       rowPos.y + (rowH - 18.0f) * 0.5f),
                            label, rh.summary, rh.detail, meta, t.cyan);
                const float segX = dotX + 20.0f;
                const float segW = std::max(36.0f, x + halfW - segX);
                if (segmented(id, ImVec2(segX, rowPos.y),
                              ImVec2(segW, rowH), items, count, &cur, t.cyan))
                    setParamValue(paramIndex, static_cast<float>(cur));
            };

            static const char* const kAutoItems[2] = { "Off", "On" };
            static const char* const kFollowItems[2] = { "Frozen", "Live In" };
            const int autoCur = values[kFreezeToggleParams[0]] > 0.5f ? 1 : 0;
            int followCur = static_cast<int>(
                values[kFreezeToggleParams[1]] + 0.5f);
            if (followCur < 0) followCur = 0;
            if (followCur > 1) followCur = 1;
            drawToggle(rowPos.x, "Auto Level", kFreezeToggleParams[0],
                       autoDesc, kAutoItems, 2, autoCur, "##frAuto");
            drawToggle(rowPos.x + halfW + halfGap, "Pitch Follow",
                       kFreezeToggleParams[1], followDesc, kFollowItems, 2,
                       followCur, "##frFollow");
            ImGui::SetCursorScreenPos(
                ImVec2(rowPos.x, rowPos.y + rowH));
        }

        (void)actionDesc;
        (void)followDesc;
        /* No footer text: the full explanation lives in the ? Help modal. */
    }
    endCard();

    /* -------- Right card: per-voice MIDI envelope ---------------------- */
    if (beginCard("##frB", p2, ImVec2(w2, size.y),
                  "Voice Envelope (ADSR)", t.violet, "MIDI Notes", t.violet))
    {
        const float cw = cardContentWidth();
        ImDrawList* dl = ImGui::GetWindowDrawList();

        rowPitchOverride_ = compact ? 20.0f : 27.0f;
        drawLabeledSlider("Env Attack", PL_PARAM_ENV_ATTACK_MS,
                          t.violet, cw, "%.0f ms");
        drawLabeledSlider("Env Decay", PL_PARAM_ENV_DECAY_MS,
                          t.violet, cw, "%.0f ms");
        drawLabeledSlider("Env Sustain", PL_PARAM_ENV_SUSTAIN_PCT,
                          t.violet, cw, "%.0f %%");
        drawLabeledSlider("Env Release", PL_PARAM_ENV_RELEASE_MS,
                          t.violet, cw, "%.0f ms");
        rowPitchOverride_ = 0.0f;

        /* Strictly proportional millisecond ADSR curve preview. */
        {
            const ImVec2 afterSliders = ImGui::GetCursorScreenPos();
            const float usableBottom = ImGui::GetWindowPos().y
                + ImGui::GetWindowSize().y - kCardPadY;
            const float curveH = std::max(compact ? 36.0f : 44.0f,
                                          usableBottom - afterSliders.y - 2.0f);
            const ImVec2 cmin(afterSliders.x, afterSliders.y);
            const ImVec2 cmax(cmin.x + cw, cmin.y + curveH);
            panel(dl, cmin, cmax, t.bgInput, t.border, 3.0f, 1.0f);

            const float aMs = clampf(
                static_cast<float>(values[PL_PARAM_ENV_ATTACK_MS]),
                0.0f, 2000.0f);
            const float dMs = clampf(
                static_cast<float>(values[PL_PARAM_ENV_DECAY_MS]),
                0.0f, 2000.0f);
            const float rMs = clampf(
                static_cast<float>(values[PL_PARAM_ENV_RELEASE_MS]),
                20.0f, 4000.0f);
            const float s01 = clampf(
                static_cast<float>(values[PL_PARAM_ENV_SUSTAIN_PCT])
                    * 0.01f, 0.0f, 1.0f);
            const float sustainRefMs = std::max(250.0f,
                                                0.25f * (aMs + dMs + rMs));
            const float totalMs = aMs + dMs + sustainRefMs + rMs;
            const float invTotal = (totalMs > 0.0f) ? (1.0f / totalMs) : 0.0f;
            const float wa = aMs * invTotal;
            const float wd = dMs * invTotal;
            const float ws = sustainRefMs * invTotal;
            const float wr = rMs * invTotal;

            const float left = cmin.x + 10.0f;
            const float right = cmax.x - 10.0f;
            const float top = cmin.y + 10.0f;
            const float bottom = cmax.y - 10.0f;
            const float pw = std::max(1.0f, right - left);
            const float ph = std::max(1.0f, bottom - top);
            auto px = [&](float u) { return left + pw * u; };
            auto py = [&](float g) { return bottom - ph * g; };

            dl->AddLine(ImVec2(left, bottom), ImVec2(right, bottom),
                        ac(t.border, 0.7f), 1.0f);
            dl->AddLine(ImVec2(left, top), ImVec2(left, bottom),
                        ac(t.border, 0.7f), 1.0f);

            ImVec2 pts[32];
            int nPts = 0;
            pts[nPts++] = ImVec2(px(0.0f), py(0.0f));
            pts[nPts++] = ImVec2(px(wa), py(1.0f));       /* vertical if 0 ms */
            for (int i = 1; i <= 12; ++i)
            {
                const float u = static_cast<float>(i) / 12.0f;
                const float g = s01 + (1.0f - s01) * std::exp(-4.6f * u);
                pts[nPts++] = ImVec2(px(wa + wd * u), py(g));
            }
            pts[nPts++] = ImVec2(px(wa + wd + ws), py(s01));
            for (int i = 1; i <= 12; ++i)
            {
                const float u = static_cast<float>(i) / 12.0f;
                const float g = s01 * std::exp(-4.6f * u);
                pts[nPts++] = ImVec2(px(wa + wd + ws + wr * u), py(g));
            }

            for (int i = 0; i + 1 < nPts; ++i)
            {
                const ImVec2 p0 = pts[i];
                const ImVec2 p1 = pts[i + 1];
                if (std::fabs(p1.x - p0.x) > 0.01f)
                {
                    dl->AddQuadFilled(ImVec2(p0.x, bottom),
                                      ImVec2(p1.x, bottom), p1, p0,
                                      ac(t.violet, 0.14f));
                }
                dl->AddLine(p0, p1, t.violet, 2.0f);
            }

            const ImVec2 vA(px(wa), py(1.0f));
            const ImVec2 vD(px(wa + wd), py(s01));
            const ImVec2 vS(px(wa + wd + ws), py(s01));
            const ImVec2 vR(px(1.0f), py(0.0f));
            dl->AddCircleFilled(vA, 2.2f, t.violet);
            dl->AddCircleFilled(vD, 2.2f, t.violet);
            dl->AddCircleFilled(vS, 2.2f, t.violet);
            dl->AddCircleFilled(vR, 2.2f, t.violet);

            text(dl, ImVec2(cmin.x + 7.0f, cmin.y + 4.0f), t.textMuted,
                 "ADSR", 8.2f, monoFont());
            ImGui::Dummy(ImVec2(cw, curveH + 2.0f));
        }

        /* No footer text: the ? Help popovers describe each control. */
    }
    endCard();
}

END_NAMESPACE_DISTRHO
