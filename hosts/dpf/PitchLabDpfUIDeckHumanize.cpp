/*
 * PitchLab - DPF Lab UI deck drawer: humanize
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
#include "pl_factor_resolver.h"
#include "pl_harmony.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"

START_NAMESPACE_DISTRHO
using namespace pldpf;
using namespace pldpf::ui_detail;

void PitchLabDpfUI::drawDeckHumanize(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;
    const float w1 = (size.x - gap) * 0.5f;
    const float w2 = size.x - w1 - gap;
    const ImVec2 p2(pos.x + w1 + gap, pos.y);

    const bool compactCard = (size.y < 190.0f);
    static const float kPresets[4][8] = {
        {  0.0f, 12.0f, 10.0f, 35.0f, 30.0f,  0.0f,  0.0f,  0.0f }, /* Off          */
        { 40.0f,  8.0f,  6.0f, 20.0f, 20.0f,  2.0f, 50.0f, 25.0f }, /* Tight Studio */
        { 65.0f, 15.0f, 11.0f, 40.0f, 35.0f,  3.5f, 50.0f, 55.0f }, /* Warm Choir   */
        { 90.0f, 24.0f, 18.0f, 65.0f, 55.0f,  5.5f, 40.0f, 80.0f }  /* Gospel Loose */
    };
    static const char* const kPresetNames[4] = {
        "Off", "Tight Studio", "Warm Choir", "Gospel Loose"
    };

    if (beginCard("##humA", pos, ImVec2(w1, size.y),
                  "HUMANIZE & LIVE VOICES", t.amber, "ORGANIC", t.amber))
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float cw = cardContentWidth();
        drawParamControl(PL_PARAM_HUMANIZE_AMOUNT, t.amber, cw);

        /* Vier Studio-Presets: reine UI-Kurzwege, keine Host-Parameter. */
        {
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            const float pad = 4.0f;
            const float bw = (cw - 3.0f * pad) / 4.0f;
            ImGui::PushID("humPresets");
            for (int i = 0; i < 4; ++i)
            {
                ImGui::PushID(i);
                const ImVec2 bp(rowPos.x + static_cast<float>(i) * (bw + pad),
                                rowPos.y);
                if (segButton(dl, "##p", bp, ImVec2(bw, 22.0f),
                              kPresetNames[i], false, t.amber))
                {
                    commitParamValue(PL_PARAM_HUMANIZE_AMOUNT, kPresets[i][0]);
                    commitParamValue(PL_PARAM_HUMANIZE_TIMING_MS,
                                     kPresets[i][1]);
                    commitParamValue(PL_PARAM_HUMANIZE_DETUNE_CENTS,
                                     kPresets[i][2]);
                    commitParamValue(PL_PARAM_HUMANIZE_SCOOP, kPresets[i][3]);
                    commitParamValue(PL_PARAM_HUMANIZE_DYNAMICS,
                                     kPresets[i][4]);
                    commitParamValue(PL_PARAM_HUMANIZE_FORMANT_SPREAD,
                                     kPresets[i][5]);
                    commitParamValue(PL_PARAM_HUMANIZE_RETRIGGER_MS,
                                     kPresets[i][6]);
                    commitParamValue(PL_PARAM_VOICE_CHARACTER,
                                     kPresets[i][7]);
                }
                ImGui::PopID();
            }
            ImGui::PopID();
            ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 26.0f));
        }

        /* WP-99d: 16-Voice-Swarm-Canvas statt 8 Textkasten.
         * X = Timing Spread, Y = Drift + Onset-Scoop, Punktgroesse =
         * Voice Dynamics, Farbe = Formant Spread. Ein 10-Frame-Schweif
         * macht den Aufwaertsbogen des Scoops sichtbar. */
        {
            const bool on = values[PL_PARAM_HUMANIZE_AMOUNT] > 0.5f;
            const float availH = ImGui::GetContentRegionAvail().y;
            const float canvasH = std::max(compactCard ? 54.0f : 92.0f,
                                           availH - 2.0f);
            const ImVec2 cmin = ImGui::GetCursorScreenPos();
            const ImVec2 cmax(cmin.x + cw, cmin.y + canvasH);
            ImGui::Dummy(ImVec2(cw, canvasH));

            dl->AddRectFilled(cmin, cmax, t.bgInput, 3.0f);
            dl->AddRect(cmin, cmax, on ? ac(t.borderStrong, 0.9f)
                                       : t.border, 3.0f, 0, 1.0f);

            const float padL = 14.0f;
            const float padR = 10.0f;
            /* WP-99e: etwas mehr Innenabstand oben/unten, damit die
             * groesseren Legenden-Labels nicht in die Punktwolke ragen. */
            const float padT = compactCard ? 13.0f : 16.0f;
            const float padB = compactCard ? 15.0f : 18.0f;
            const float x0 = cmin.x + padL;
            const float xMax = std::max(x0 + 20.0f, cmax.x - padR);
            const float yTop = cmin.y + padT;
            const float yBot = std::max(yTop + 18.0f, cmax.y - padB);
            const float yMid = 0.5f * (yTop + yBot);
            const float halfH = 0.5f * (yBot - yTop);

            /* Dezente Zeitraster (10/20/30 ms) und +-100-ct-Linien. */
            for (int gi = 1; gi <= 2; ++gi)
            {
                const float gx = x0 + (xMax - x0)
                                 * static_cast<float>(gi) / 3.0f;
                dl->AddLine(ImVec2(gx, yTop), ImVec2(gx, yBot),
                            ac(t.border, 0.45f), 1.0f);
            }
            const float g100 = halfH * (100.0f / 145.0f);
            dl->AddLine(ImVec2(x0, yMid - g100), ImVec2(xMax, yMid - g100),
                        ac(t.border, 0.35f), 1.0f);
            dl->AddLine(ImVec2(x0, yMid + g100), ImVec2(xMax, yMid + g100),
                        ac(t.border, 0.35f), 1.0f);

            /* 0-ct-Mitte und 0-ms-Onset-Linie. */
            dl->AddLine(ImVec2(x0, yMid), ImVec2(xMax, yMid),
                        ac(t.borderStrong, 0.95f), 1.0f);
            dl->AddLine(ImVec2(x0, yTop), ImVec2(x0, yBot),
                        t.borderStrong, 1.0f);

            int activeCount = 0;
            for (int v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
            {
                const int state = haveUi_ ? ui_.voiceState[v]
                                          : PL_VOICE_IDLE;
                if (state != PL_VOICE_IDLE)
                    ++activeCount;
            }

            /* Mikro-Legende: keine Zahlen, nur die vier Dimensionen.
             * WP-99e: groessere Schrift (9,5 px, kompakt 8,5 px), damit
             * die Achsen-Labels auf 1140x800 UND 760x640 lesbar sind. */
            {
                const float fs = compactCard ? 8.5f : 9.5f;
                const float fsPill = compactCard ? 9.0f : 10.0f;
                const float ly = cmin.y + (compactCard ? 6.5f : 7.5f);

                text(dl, ImVec2(x0 + 3.0f, cmin.y + 3.0f), t.textMuted,
                     "SWARM", fs, monoFont());
                {
                    const float lx = x0 + (compactCard ? 46.0f : 52.0f);
                    dl->AddCircleFilled(ImVec2(lx, ly), 2.8f, t.cyan);
                    text(dl, ImVec2(lx + 6.0f, cmin.y + 2.5f),
                         t.textMuted, "-Fmt", fs, monoFont());
                    dl->AddCircleFilled(
                        ImVec2(lx + (compactCard ? 36.0f : 42.0f), ly),
                        2.8f, t.violet);
                    text(dl,
                         ImVec2(lx + (compactCard ? 36.0f : 42.0f) + 6.0f,
                                cmin.y + 2.5f),
                         t.textMuted, "+Fmt", fs, monoFont());
                }
                if (activeCount > 0)
                {
                    char pill[16];
                    std::snprintf(pill, sizeof(pill), "%dv", activeCount);
                    textRight(dl, ImVec2(xMax - 2.0f, cmin.y + 3.0f),
                              on ? t.emerald : t.textMuted, pill, fsPill,
                              monoFont());
                }
                text(dl,
                     ImVec2(cmin.x + 4.0f,
                            cmax.y - (compactCard ? 12.5f : 14.0f)),
                     t.textMuted, "0 ms", fs, monoFont());
                textRight(dl,
                          ImVec2(cmax.x - 4.0f,
                                 cmax.y - (compactCard ? 12.5f : 14.0f)),
                          t.textMuted, "Delay \xe2\x86\x92", fs,
                          monoFont());
            }

            for (int v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
            {
                const bool vActive = on && haveUi_
                    && ui_.voiceState[v] != PL_VOICE_IDLE;
                if (!vActive)
                {
                    swarmTrailCount_[v] = 0;
                    if (on)
                    {
                        /* Ruhende Stimme: nur ein blasser Tick an 0 ms. */
                        dl->AddCircleFilled(ImVec2(x0, yMid), 1.0f,
                                            ac(t.textMuted, 0.25f));
                    }
                    continue;
                }

                const float delayMs = ui_.voiceHumDelayMs[v];
                const float cents = ui_.voiceHumCents[v];
                const float fmtPct = ui_.voiceHumFormantPct[v];
                const float gain = ui_.voiceHumGain[v];

                float px = x0 + clampf(delayMs / 30.0f, 0.0f, 1.0f)
                                * (xMax - x0);
                if (delayMs < 0.05f)
                    px += (static_cast<float>(v % 3) - 1.0f) * 1.2f;
                px = clampf(px, x0, xMax);

                const float ny = cents / (std::fabs(cents) + 45.0f);
                const float py = clampf(yMid - ny * halfH, yTop, yBot);

                float r = clampf(4.2f + (gain - 1.0f) * 11.0f, 2.4f, 6.8f);
                if (compactCard)
                    r *= 0.85f;

                const float nf = clampf(fmtPct / 15.0f, -1.0f, 1.0f);
                const ImU32 col = (nf < 0.0f)
                    ? mix(t.amber, t.cyan, -nf)
                    : mix(t.amber, t.violet, nf);

                /* Bewegungs-Schweif: einmal pro Frame fortschreiben. */
                int& head = swarmTrailHead_[v];
                int& count = swarmTrailCount_[v];
                swarmTrailX_[v][head] = px;
                swarmTrailY_[v][head] = py;
                head = (head + 1) % kSwarmTrailLen;
                if (count < kSwarmTrailLen)
                    ++count;

                for (int k = 1; k < count; ++k)
                {
                    const int i0 = (head - count + k - 1
                                    + kSwarmTrailLen) % kSwarmTrailLen;
                    const int i1 = (i0 + 1) % kSwarmTrailLen;
                    const float u = static_cast<float>(k)
                                  / static_cast<float>(kSwarmTrailLen);
                    dl->AddLine(
                        ImVec2(swarmTrailX_[v][i0], swarmTrailY_[v][i0]),
                        ImVec2(swarmTrailX_[v][i1], swarmTrailY_[v][i1]),
                        ac(col, 0.05f + 0.50f * u), 1.0f + u);
                }

                dl->AddCircleFilled(ImVec2(px, py), r + 2.5f,
                                    ac(col, 0.20f));
                dl->AddCircleFilled(ImVec2(px, py), r, ac(col, 0.95f));
            }

            if (ImGui::IsMouseHoveringRect(cmin, cmax))
            {
                ImGui::SetTooltip(
                    "Voice Swarm\n"
                    "X = Timing Spread (0..30 ms)\n"
                    "Y + trail = Pitch Drift & Onset Scoop\n"
                    "Size = Voice Dynamics\n"
                    "Color = Formant Spread (cyan - / magenta +)");
            }
        }
    }
    endCard();

    if (beginCard("##humB", p2, ImVec2(w2, size.y),
                  "VOCAL CHARACTER", t.amber, "0 ms latency", t.textMuted))
    {
        const float cw = cardContentWidth();
        /* WP-110b: sieben Slider muessen auch im kompakten 760x640-Deck
         * ohne Clipping und ohne Scrollbar passen -> etwas engerer
         * Zeilenabstand. Nur bei wirklich kurzem Deck (760x640), nicht
         * beim normalen 1140x800-Deck. */
        rowPitchOverride_ = (size.y < 240.0f) ? 20.0f : 23.0f;
        drawLabeledSlider("Timing Spread", PL_PARAM_HUMANIZE_TIMING_MS,
                          t.amber, cw, "%.1f ms");
        drawLabeledSlider("Pitch Drift", PL_PARAM_HUMANIZE_DETUNE_CENTS,
                          t.amber, cw, "%.1f ct");
        drawLabeledSlider("Onset Scoop", PL_PARAM_HUMANIZE_SCOOP,
                          t.amber, cw, "%.0f %%");
        drawLabeledSlider("Voice Dynamics", PL_PARAM_HUMANIZE_DYNAMICS,
                          t.amber, cw, "%.0f %%");
        drawLabeledSlider("Formant Spread",
                          PL_PARAM_HUMANIZE_FORMANT_SPREAD,
                          t.amber, cw, "%.1f %%");
        drawLabeledSlider("Voice Character", PL_PARAM_VOICE_CHARACTER,
                          t.amber, cw, "%.0f %%");
        drawLabeledSlider("Attack Retrigger",
                          PL_PARAM_HUMANIZE_RETRIGGER_MS,
                          t.amber, cw, "%.0f ms");
        rowPitchOverride_ = 0.0f;
        ImGui::Spacing();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
        {
            const bool humOn = values[PL_PARAM_HUMANIZE_AMOUNT] > 0.5f;
            const bool spreadOn =
                humOn && values[PL_PARAM_HUMANIZE_FORMANT_SPREAD] > 0.05f;
            const bool charOn =
                humOn && values[PL_PARAM_VOICE_CHARACTER] > 0.5f;
            const int fMode =
                static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
            const int pitchSource =
                static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
            const bool scoopHint = pitchSource == PL_SRC_FIXED_STACK
                && humOn && values[PL_PARAM_HUMANIZE_SCOOP] > 0.5f
                && values[PL_PARAM_HUMANIZE_RETRIGGER_MS] < 0.5f;
            if (spreadOn && fMode != 1)
                ImGui::TextColored(toVec4(t.amber),
                    "Formant Spread requires Formant Mode: Preserve");
            else if (charOn && fMode == 0)
                ImGui::TextColored(toVec4(t.amber),
                    "Voice Character requires Formant Preserve/Flat");
            else if (scoopHint)
                ImGui::TextColored(toVec4(t.amber),
                    "Tip: Fixed Stack voices run continuously — raise "
                    "Attack Retrigger (> 0 ms) so Onset Scoop re-fires on "
                    "new syllables.");
        }
        ImGui::PopTextWrapPos();
    }
    endCard();
    return;
}

END_NAMESPACE_DISTRHO
