/*
 * PitchLab - DPF Lab UI deck drawer: Audio Freeze / Vocal Synth & ADSR.
 *
 * WP-114: dedicated deck tab appended at index 7 so saved deck tabs 0..6
 * remain valid. Every control is bound directly to the host parameter
 * descriptor; the status strip and ADSR curve are pure telemetry drawings.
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

    /* -------- Left card: capture, loop and auto-level ------------------ */
    if (beginCard("##frA", pos, ImVec2(w1, size.y),
                  "Audio Freeze / Vocal Synth", t.cyan, stateBadge, stCol))
    {
        const float cw = cardContentWidth();
        ImDrawList* dl = ImGui::GetWindowDrawList();

        /* Live status strip with state, loop length, auto gain and playhead. */
        {
            const ImVec2 rp = ImGui::GetCursorScreenPos();
            const float stripH = compact ? 44.0f : 58.0f;
            const ImVec2 smin(rp.x, rp.y);
            const ImVec2 smax(rp.x + cw, rp.y + stripH);
            panel(dl, smin, smax, t.bgInput, t.border, 3.0f, 1.0f);

            const char* stateTxt = (st == PL_FREEZE_STATE_RECORDING)
                ? "RECORDING" : ((st == PL_FREEZE_STATE_FROZEN)
                    ? "FROZEN LOOP" : "LIVE THRU");
            text(dl, ImVec2(smin.x + 10.0f, smin.y + (compact ? 4.0f : 7.0f)),
                 stCol, stateTxt, compact ? 9.8f : 10.5f, monoFont());

            const float gain = haveUi_ ? ui_.freezeNormGain : 1.0f;
            const float gainDb = linearToDb(std::max(gain, 1.0e-5f));
            bool autoOn = values[PL_PARAM_FREEZE_AUTO_LEVEL] > 0.5f;
            char gainTxt[40];
            std::snprintf(gainTxt, sizeof(gainTxt), "%s %+.1f dB",
                          autoOn ? "Auto" : "Gain", gainDb);
            textRight(dl, ImVec2(smax.x - 10.0f,
                                 smin.y + (compact ? 4.0f : 7.0f)),
                      autoOn ? t.emerald : t.textMuted, gainTxt,
                      9.0f, monoFont());

            char loopTxt[64];
            const float loopSec = haveUi_ ? ui_.freezeLoopSec : 0.0f;
            const double sr = vizSampleRate();
            std::snprintf(loopTxt, sizeof(loopTxt),
                          "%s  ·  %.2f s%s",
                          choiceLabel(PL_PARAM_FREEZE_MODE), loopSec,
                          (st == PL_FREEZE_STATE_RECORDING) ? " rec" : "");
            text(dl, ImVec2(smin.x + 10.0f,
                            smin.y + (compact ? 17.0f : 23.0f)),
                 t.textSecond, loopTxt, compact ? 8.5f : 9.0f, uiFont());

            const float barL = smin.x + 10.0f;
            const float barR = smax.x - 10.0f;
            const float barY = smin.y + (compact ? 31.0f : 43.0f);
            dl->AddRectFilled(ImVec2(barL, barY), ImVec2(barR, barY + 6.0f),
                              t.bgElevated, 3.0f);
            float pos01 = haveUi_ ? clampf(ui_.freezePlayPos01, 0.0f, 1.0f)
                                  : 0.0f;
            if (st == PL_FREEZE_STATE_RECORDING && sr > 0.0)
            {
                const float recSec = static_cast<float>(
                    PL_FREEZE_MAX_SEC);
                pos01 = clampf(loopSec / std::max(recSec, 0.001f), 0.0f, 1.0f);
            }
            if (pos01 > 0.001f)
                dl->AddRectFilled(ImVec2(barL, barY),
                                  ImVec2(barL + (barR - barL) * pos01,
                                         barY + 6.0f),
                                  stCol, 3.0f);

            ImGui::Dummy(ImVec2(cw, stripH + (compact ? 4.0f : 6.0f)));
        }

        rowPitchOverride_ = compact ? 20.0f : 0.0f;
        drawParamControl(PL_PARAM_FREEZE_ACTIVE, t.cyan, cw);
        drawParamControl(PL_PARAM_FREEZE_MODE, t.cyan, cw);
        drawLabeledSlider("Retro Length", PL_PARAM_FREEZE_PHRASE_SEC,
                          t.cyan, cw, "%.1f s");
        drawLabeledSlider("Loop Crossfade", PL_PARAM_FREEZE_XFADE_MS,
                          t.cyan, cw, "%.0f ms");
        drawParamControl(PL_PARAM_FREEZE_AUTO_LEVEL, t.cyan, cw);
        rowPitchOverride_ = 0.0f;

        if (!compact)
        {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
            ImGui::TextColored(toVec4(t.textMuted),
                "Tone modes capture a 250 ms vowel; Phrase modes loop up to 8 s. "
                "The loop feeds the pitch engine and detector while Dry stays on "
                "the live input. 0 ms extra latency.");
            ImGui::PopTextWrapPos();
        }
    }
    endCard();

    /* -------- Right card: per-voice MIDI envelope ---------------------- */
    if (beginCard("##frB", p2, ImVec2(w2, size.y),
                  "Voice Envelope (ADSR)", t.violet, "MIDI Notes", t.violet))
    {
        const float cw = cardContentWidth();
        ImDrawList* dl = ImGui::GetWindowDrawList();

        rowPitchOverride_ = compact ? 20.0f : 0.0f;
        drawLabeledSlider("Env Attack", PL_PARAM_ENV_ATTACK_MS,
                          t.violet, cw, "%.0f ms");
        drawLabeledSlider("Env Decay", PL_PARAM_ENV_DECAY_MS,
                          t.violet, cw, "%.0f ms");
        drawLabeledSlider("Env Sustain", PL_PARAM_ENV_SUSTAIN_PCT,
                          t.violet, cw, "%.0f %%");
        drawLabeledSlider("Env Release", PL_PARAM_ENV_RELEASE_MS,
                          t.violet, cw, "%.0f ms");
        rowPitchOverride_ = 0.0f;

        /* Compact live ADSR curve preview (pure ImDrawList, no DSP work). */
        {
            const ImVec2 rp = ImGui::GetCursorScreenPos();
            const float curveH = compact ? 58.0f : 82.0f;
            const ImVec2 cmin(rp.x, rp.y);
            const ImVec2 cmax(rp.x + cw, rp.y + curveH);
            panel(dl, cmin, cmax, t.bgInput, t.border, 3.0f, 1.0f);

            const float a = clampf(static_cast<float>(
                values[PL_PARAM_ENV_ATTACK_MS]) / 2000.0f, 0.0f, 1.0f);
            const float d = clampf(static_cast<float>(
                values[PL_PARAM_ENV_DECAY_MS]) / 2000.0f, 0.0f, 1.0f);
            const float r = clampf(static_cast<float>(
                values[PL_PARAM_ENV_RELEASE_MS] - 20.0) / 3980.0f,
                0.0f, 1.0f);
            const float s = clampf(static_cast<float>(
                values[PL_PARAM_ENV_SUSTAIN_PCT]) / 100.0f, 0.0f, 1.0f);

            float wa = 0.16f + 0.18f * a;
            float wd = 0.16f + 0.18f * d;
            float wr = 0.16f + 0.18f * r;
            float ws = 1.0f - wa - wd - wr;
            if (ws < 0.12f)
            {
                const float k = 0.88f / (wa + wd + wr);
                wa *= k;
                wd *= k;
                wr *= k;
                ws = 0.12f;
            }

            const float left = cmin.x + 12.0f;
            const float right = cmax.x - 12.0f;
            const float top = cmin.y + 12.0f;
            const float bottom = cmax.y - 12.0f;
            const float pw = right - left;
            const float ph = bottom - top;
            auto px = [&](float u) { return left + pw * u; };
            auto py = [&](float g) { return bottom - ph * g; };

            const float x1 = wa;
            const float x2 = x1 + wd;
            const float x3 = x2 + ws;
            const float x4 = 1.0f;

            dl->AddLine(ImVec2(left, bottom), ImVec2(right, bottom),
                        ac(t.border, 0.7f), 1.0f);
            dl->AddLine(ImVec2(left, top), ImVec2(left, bottom),
                        ac(t.border, 0.7f), 1.0f);
            dl->AddLine(ImVec2(px(x1), top), ImVec2(px(x1), bottom),
                        ac(t.border, 0.35f), 1.0f);
            dl->AddLine(ImVec2(px(x2), top), ImVec2(px(x2), bottom),
                        ac(t.border, 0.35f), 1.0f);
            dl->AddLine(ImVec2(px(x3), top), ImVec2(px(x3), bottom),
                        ac(t.border, 0.35f), 1.0f);

            ImVec2 prev(px(0.0f), py(0.0f));
            ImVec2 cur(px(x1), py(1.0f));
            dl->AddLine(prev, cur, t.violet, 2.0f);
            prev = cur;

            /* Decay: exponential-like approach to sustain. */
            for (int i = 1; i <= 12; ++i)
            {
                const float u = static_cast<float>(i) / 12.0f;
                const float g = s + (1.0f - s) * std::exp(-4.6f * u);
                cur = ImVec2(px(x1 + (x2 - x1) * u), py(g));
                dl->AddLine(prev, cur, t.violet, 2.0f);
                prev = cur;
            }
            /* Sustain plateau. */
            cur = ImVec2(px(x3), py(s));
            dl->AddLine(prev, cur, t.violet, 2.0f);
            prev = cur;
            /* Release: exponential swing to zero. */
            for (int i = 1; i <= 12; ++i)
            {
                const float u = static_cast<float>(i) / 12.0f;
                const float g = s * std::exp(-4.6f * u);
                cur = ImVec2(px(x3 + (x4 - x3) * u), py(g));
                dl->AddLine(prev, cur, t.violet, 2.0f);
                prev = cur;
            }

            text(dl, ImVec2(cmin.x + 8.0f, cmin.y + 4.0f), t.textMuted,
                 "ADSR", 8.0f, monoFont());
            ImGui::Dummy(ImVec2(cw, curveH + (compact ? 4.0f : 6.0f)));
        }

        if (!compact)
        {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
            ImGui::TextColored(toVec4(t.textMuted),
                "Shapes MIDI notes (MIDI Mono / MIDI Poly). Free, Scale, MIDI "
                "Chord and Fixed Stack held voices stay unaffected. Defaults "
                "(0 / 0 / 100 % / 20 ms) are a bit-identical bypass.");
            ImGui::PopTextWrapPos();
        }
    }
    endCard();
}

END_NAMESPACE_DISTRHO
