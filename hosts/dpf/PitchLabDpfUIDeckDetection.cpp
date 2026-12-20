/*
 * PitchLab - DPF Lab UI deck drawer: detection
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

void PitchLabDpfUI::drawDeckDetection(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;
    const float w1 = (size.x - gap) * 0.5f;
    const float w2 = size.x - w1 - gap;
    const ImVec2 p2(pos.x + w1 + gap, pos.y);

    /* Detection (WP-97: Input 1 Main / Input 2 Sidechain sub-tabs). */
    if (beginCard("##detA", pos, ImVec2(w1, size.y),
                  "Pitch Detection", t.cyan,
                  "0 smp audio latency", t.cyan))
    {
        const float cw = cardContentWidth();
        ImDrawList* dl = ImGui::GetWindowDrawList();

        /* 2-segment sub-tab bar across the full card width. */
        {
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            const float pad = 4.0f;
            const float bw = (cw - pad) * 0.5f;
            ImGui::PushID("detSubTabs");
            if (segButton(dl, "##st0", rowPos, ImVec2(bw, 24.0f),
                          "Input 1 (Main)", detSubTab_ == 0, t.cyan))
                detSubTab_ = 0;
            if (segButton(dl, "##st1",
                          ImVec2(rowPos.x + bw + pad, rowPos.y),
                          ImVec2(bw, 24.0f), "Input 2 (Sidechain)",
                          detSubTab_ == 1, t.cyan))
                detSubTab_ = 1;
            ImGui::PopID();
            ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 28.0f));
        }

        /* Four per-input Quick-Presets. They never touch the chosen detector. */
        {
            static const float kDetPresets[4][7] = {
                /* profile, minHz, maxHz, gateDb, conf, yin, smoothing */
                { 0.0f,  60.0f, 1200.0f, -66.0f, 0.70f, 0.15f, 1.00f }, /* Vocal   */
                { 1.0f,  25.0f,  600.0f, -36.0f, 0.70f, 0.15f, 0.60f }, /* Bass    */
                { 0.0f, 350.0f, 4000.0f, -54.0f, 0.70f, 0.15f, 0.80f }, /* Whistle */
                { 0.0f,  25.0f, 1200.0f, -66.0f, 0.70f, 0.15f, 1.00f }  /* Full    */
            };
            static const char* const kDetPresetNames[4] = {
                "Vocal", "Bass", "Whistle", "Full"
            };
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            const float pad = 4.0f;
            const float bw = (cw - 3.0f * pad) / 4.0f;
            ImGui::PushID("detPresets");
            for (int i = 0; i < 4; ++i)
            {
                ImGui::PushID(i);
                const ImVec2 bp(rowPos.x + static_cast<float>(i) * (bw + pad),
                                rowPos.y);
                if (segButton(dl, "##p", bp, ImVec2(bw, 22.0f),
                              kDetPresetNames[i], false, t.cyan))
                {
                    if (detSubTab_ == 0)
                    {
                        commitParamValue(PL_PARAM_DETECTION_PROFILE,
                                         kDetPresets[i][0]);
                        commitParamValue(PL_PARAM_PITCH_MIN_HZ,
                                         kDetPresets[i][1]);
                        commitParamValue(PL_PARAM_PITCH_MAX_HZ,
                                         kDetPresets[i][2]);
                        commitParamValue(PL_PARAM_LEVEL_GATE_DB,
                                         kDetPresets[i][3]);
                        commitParamValue(PL_PARAM_CONFIDENCE_GATE,
                                         kDetPresets[i][4]);
                        commitParamValue(PL_PARAM_PITCH_THRESHOLD,
                                         kDetPresets[i][5]);
                        commitParamValue(PL_PARAM_TRACKING_RESPONSIVENESS,
                                         kDetPresets[i][6]);
                    }
                    else
                    {
                        /* Input 2: same profile/range/gate values, no Input-1
                         * changes. */
                        commitParamValue(PL_PARAM_REF_DETECTION_PROFILE,
                                         kDetPresets[i][0]);
                        commitParamValue(PL_PARAM_REF_PITCH_MIN_HZ,
                                         kDetPresets[i][1]);
                        commitParamValue(PL_PARAM_REF_PITCH_MAX_HZ,
                                         kDetPresets[i][2]);
                        commitParamValue(PL_PARAM_REF_LEVEL_GATE_DB,
                                         kDetPresets[i][3]);
                    }
                }
                ImGui::PopID();
            }
            ImGui::PopID();
            ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 26.0f));
        }

        if (detSubTab_ == 0)
        {
            drawParamControl(PL_PARAM_PITCH_DETECTOR, t.cyan, cw);
            drawParamControl(PL_PARAM_DETECTION_PROFILE, t.cyan, cw);
            drawLabeledSlider("Tuning (A4)", PL_PARAM_A4, t.cyan, cw,
                              "%.1f Hz");
            drawLabeledSlider("Pitch Min", PL_PARAM_PITCH_MIN_HZ, t.cyan, cw,
                              "%.0f Hz");
            drawLabeledSlider("Pitch Max", PL_PARAM_PITCH_MAX_HZ, t.cyan, cw,
                              "%.0f Hz");
        }
        else
        {
            drawParamControl(PL_PARAM_REF_PITCH_DETECTOR, t.cyan, cw);
            drawParamControl(PL_PARAM_REF_DETECTION_PROFILE, t.cyan, cw);
            drawLabeledSlider("Pitch Min", PL_PARAM_REF_PITCH_MIN_HZ, t.cyan,
                              cw, "%.0f Hz");
            drawLabeledSlider("Pitch Max", PL_PARAM_REF_PITCH_MAX_HZ, t.cyan,
                              cw, "%.0f Hz");
            {
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                if (segButton(dl, "##copyMain", rowPos, ImVec2(cw, 22.0f),
                              "Copy from Input 1", false, t.cyan))
                {
                    commitParamValue(PL_PARAM_REF_PITCH_DETECTOR,
                                     values[PL_PARAM_PITCH_DETECTOR]);
                    commitParamValue(PL_PARAM_REF_DETECTION_PROFILE,
                                     values[PL_PARAM_DETECTION_PROFILE]);
                    commitParamValue(PL_PARAM_REF_PITCH_MIN_HZ,
                                     values[PL_PARAM_PITCH_MIN_HZ]);
                    commitParamValue(PL_PARAM_REF_PITCH_MAX_HZ,
                                     values[PL_PARAM_PITCH_MAX_HZ]);
                    commitParamValue(PL_PARAM_REF_LEVEL_GATE_DB,
                                     values[PL_PARAM_LEVEL_GATE_DB]);
                }
                ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 26.0f));
            }
        }
    }
    endCard();

    if (beginCard("##detB", p2, ImVec2(w2, size.y), "Gating & Tracking", t.cyan,
                  "12 kHz internal", t.cyan))
    {
        const float cw = cardContentWidth();
        if (detSubTab_ == 0)
            drawLabeledSlider("Level Gate", PL_PARAM_LEVEL_GATE_DB, t.cyan,
                              cw, "%.1f dBFS");
        else
            drawLabeledSlider("Sidechain Level Gate",
                              PL_PARAM_REF_LEVEL_GATE_DB, t.cyan, cw,
                              "%.1f dBFS");

        if (detSubTab_ == 1)
            ImGui::TextColored(toVec4(t.textMuted),
                               "Shared (Main & Sidechain)");

        drawLabeledSlider("Confidence Gate", PL_PARAM_CONFIDENCE_GATE, t.cyan,
                          cw, "%.2f");
        {
            const int det = static_cast<int>(
                (detSubTab_ == 0 ? values[PL_PARAM_PITCH_DETECTOR]
                                 : values[PL_PARAM_REF_PITCH_DETECTOR])
                + 0.5f);
            drawLabeledSlider(det == PL_DETECT_ALGO_MPM ? "MPM Sensitivity"
                                                        : "YIN Threshold",
                              PL_PARAM_PITCH_THRESHOLD, t.cyan, cw, "%.3f");
        }
        drawLabeledSlider("Tracking Smoothing", PL_PARAM_TRACKING_RESPONSIVENESS,
                          t.cyan, cw, "%.2f x");
        /* WP-96b: Detector Sync as 3-way choice; the target slider only shows
         * in Manual, Auto shows a live status line. */
        drawParamControl(PL_PARAM_DETECTOR_SYNC_MODE, t.cyan, cw);
        {
            const int syncMode = static_cast<int>(
                values[PL_PARAM_DETECTOR_SYNC_MODE] + 0.5f);
            if (syncMode == PL_POLY_SYNC_MANUAL)
            {
                drawLabeledSlider("Sync Target", PL_PARAM_DETECTOR_SYNC_MS,
                                  t.cyan, cw, "%.0f ms");
            }
            else if (syncMode == PL_POLY_SYNC_AUTO)
            {
                const int src = static_cast<int>(
                    values[PL_PARAM_PITCH_SOURCE] + 0.5f);
                const int ref = static_cast<int>(
                    values[PL_PARAM_PITCH_REFERENCE] + 0.5f);
                const bool detNeeded =
                    !(src == PL_SRC_FREE || src == PL_SRC_FIXED_STACK
                      || ((src == PL_SRC_MIDI_MONO
                           || src == PL_SRC_MIDI_POLY)
                          && ref == PL_REF_FIXED_A4));
                char status[160];
                if (!detNeeded)
                    std::snprintf(status, sizeof(status),
                                  "Auto: 0 ms (not needed in Free / Fixed "
                                  "Stack / Fixed Root)");
                else
                {
                    const int det = static_cast<int>(
                        values[PL_PARAM_PITCH_DETECTOR] + 0.5f);
                    const int prof = static_cast<int>(
                        values[PL_PARAM_DETECTION_PROFILE] + 0.5f);
                    double autoMs = static_cast<double>(
                        pl_pitch_detect_nominal_sync_ms(
                            det, prof, values[PL_PARAM_PITCH_MIN_HZ]));
                    if (src == PL_SRC_REFERENCE)
                    {
                        const int rDet = static_cast<int>(
                            values[PL_PARAM_REF_PITCH_DETECTOR] + 0.5f);
                        const int rProf = static_cast<int>(
                            values[PL_PARAM_REF_DETECTION_PROFILE] + 0.5f);
                        const double rMs = static_cast<double>(
                            pl_pitch_detect_nominal_sync_ms(
                                rDet, rProf,
                                values[PL_PARAM_REF_PITCH_MIN_HZ]));
                        if (rMs > autoMs)
                            autoMs = rMs;
                    }
                    std::snprintf(status, sizeof(status),
                                  "Auto target: %.0f ms (0 ms extra if motor >= %.0f ms)",
                                  autoMs, autoMs);
                }
                ImGui::TextColored(toVec4(t.textSecond), "%s", status);
            }
        }
        drawLabeledSlider("Wet Attack Swell", PL_PARAM_WET_ATTACK_SWELL_MS,
                          t.cyan, cw, "%.0f ms");
    }
    endCard();
}

END_NAMESPACE_DISTRHO
