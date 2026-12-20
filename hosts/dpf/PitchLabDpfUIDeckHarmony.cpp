/*
 * PitchLab - DPF Lab UI deck drawer: harmony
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

void PitchLabDpfUI::drawDeckHarmony(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;
    const float w1 = (size.x - gap) * 0.5f;
    const float w2 = size.x - w1 - gap;
    const ImVec2 p2(pos.x + w1 + gap, pos.y);

    const int srcNow = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
    const bool scaleMode = (srcNow == 4);
    const bool chordMode = (srcNow == 5);
    const bool stackMode = (srcNow == PL_SRC_FIXED_STACK);
    const bool harmonyActive = scaleMode || chordMode;
    const bool compactCard = (size.y < 190.0f);
    const int keyNow = static_cast<int>(values[PL_PARAM_HARMONY_KEY] + 0.5f);
    const int scaleNow = static_cast<int>(values[PL_PARAM_HARMONY_SCALE] + 0.5f);
    const uint16_t mask = pl_harmony_scale_mask(
        keyNow, static_cast<PL_HarmonyScale>(scaleNow));

    /* WP-99: Pitch Mode = Fixed Stack. Das Harmony-Deck wird zur
     * Stapel-Ansicht: fuenf Ein-Klick-Presets, Fill-Schalter, Live-
     * Stimmenanzeige und ein kompaktes 2x4-Slot-Raster. */
    if (stackMode)
    {
        static const int kStackPresets[5][PL_STACK_MAX_SLOTS] = {
            {   0, -25, -25, -25, -25, -25, -25, -25 }, /* Unison  */
            { -12,   0,  12, -25, -25, -25, -25, -25 }, /* Octaver */
            { -12,   0,   7,  12, -25, -25, -25, -25 }, /* Power   */
            { -12,   0,   7,  12,  19,  24, -25, -25 }, /* Organ   */
            {   0, -25, -25, -25, -25, -25, -25, -25 }  /* Clear   */
        };
        static const int kStackPresetFill[5] = { 1, 0, 0, 0, 0 };
        static const char* const kStackPresetNames[5] = {
            "Unison", "Octaver", "Power", "Organ", "Clear"
        };
        const bool fillOn = values[PL_PARAM_STACK_FILL] > 0.5f;
        const int maxV = clampi(static_cast<int>(
            std::lround(values[PL_PARAM_MAX_VOICES])), 1, PL_MAX_VOICES);
        int offsets[PL_STACK_MAX_SLOTS];
        int activeOffsets[PL_STACK_MAX_SLOTS];
        int nAct = 0;
        int nOut;
        for (int i = 0; i < PL_STACK_MAX_SLOTS; ++i)
            offsets[i] = static_cast<int>(
                std::lround(values[PL_PARAM_STACK_SLOT_1 + i]));
        for (int i = 0; i < PL_STACK_MAX_SLOTS; ++i)
            if (offsets[i] > PL_STACK_SLOT_OFF)
                activeOffsets[nAct++] = offsets[i];
        nOut = (nAct == 0) ? 0
                           : (fillOn ? maxV : std::min(nAct, maxV));

        if (beginCard("##hmA", pos, ImVec2(w1, size.y),
                      "FIXED STACK & PRESETS", t.emerald, "ACTIVE",
                      t.emerald))
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float cw = cardContentWidth();

            /* Fuenf Schnell-Presets: reine UI-Kurzwege (setzen alle acht
             * Slots plus Fill), keine Host-Parameter. */
            {
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                const float pad = 4.0f;
                const float bw = (cw - 4.0f * pad) / 5.0f;
                ImGui::PushID("stackPresets");
                for (int i = 0; i < 5; ++i)
                {
                    ImGui::PushID(i);
                    const ImVec2 bp(
                        rowPos.x + static_cast<float>(i) * (bw + pad),
                        rowPos.y);
                    if (segButton(dl, "##p", bp, ImVec2(bw, 22.0f),
                                  kStackPresetNames[i], false, t.emerald))
                    {
                        for (int k = 0; k < PL_STACK_MAX_SLOTS; ++k)
                            commitParamValue(PL_PARAM_STACK_SLOT_1 + k,
                                static_cast<float>(kStackPresets[i][k]));
                        commitParamValue(PL_PARAM_STACK_FILL,
                                         kStackPresetFill[i] ? 1.0f : 0.0f);
                    }
                    ImGui::PopID();
                }
                ImGui::PopID();
                ImGui::SetCursorScreenPos(
                    ImVec2(rowPos.x, rowPos.y + 26.0f));
            }

            drawParamControl(PL_PARAM_STACK_FILL, t.emerald, cw);

            /* Live-Stimmenanzeige: dieselbe Zaehllogik wie der
             * Audio-Thread (Fill-Repeat bzw. min(Slots, Max Voices)). */
            {
                char line[192];
                if (nAct == 0)
                {
                    std::snprintf(line, sizeof(line),
                                  "All slots Off (wet silent)");
                }
                else if (nAct == 1)
                {
                    char off[16];
                    stackSlotLabel(offsets[0], off, sizeof(off));
                    std::snprintf(line, sizeof(line),
                                  "Active: %d / %d voices "
                                  "(Fill from 1 slot: %s)",
                                  nOut, maxV, off);
                }
                else
                {
                    /* Nur die tatsaechlich klingenden Slots listen: bei
                     * Fill zyklisch bis nOut, sonst die ersten nOut. */
                    char list[96];
                    size_t used = 0;
                    int shown = 0;
                    list[0] = '\0';
                    for (int i = 0; i < nOut && shown < PL_STACK_MAX_SLOTS;
                         ++i)
                    {
                        char one[16];
                        const int st = fillOn
                            ? activeOffsets[i % nAct] : activeOffsets[i];
                        stackSlotLabel(st, one, sizeof(one));
                        const char* sep = (used > 0) ? ", " : "";
                        std::snprintf(list + used, sizeof(list) - used,
                                      "%s%s", sep, one);
                        used = std::strlen(list);
                        ++shown;
                        if (used + 16 >= sizeof(list))
                            break;
                    }
                    std::snprintf(line, sizeof(line),
                                  "Active: %d / %d voices (%s)",
                                  nOut, maxV, list);
                }
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
                ImGui::TextColored(toVec4((nAct > 0) ? t.emerald
                                                     : t.textMuted),
                                   "%s", line);
                ImGui::TextColored(toVec4(t.textMuted),
                    "0 ms extra sync - combine with Humanize, Formant "
                    "Spread & Stereo Spread");
                ImGui::PopTextWrapPos();
            }
        }
        endCard();

        if (beginCard("##hmB", p2, ImVec2(w2, size.y),
                      "VOICE OFFSETS (-24..+24 st)", t.emerald, nullptr,
                      t.emerald))
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float cw = cardContentWidth();
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            /* WP-99b: Acht gestapelte Zeilen brauchen 166 px. Bei kurzen
             * Karten (z. B. 760x640) bleibt dafuer kein Platz; dann
             * automatisch 2 Spalten x 4 Zeilen (97 px) - ohne Scrollbalken
             * und ohne Clipping. */
            const float availH = ImGui::GetContentRegionAvail().y;
            const bool compactCard = (availH < 190.0f);

            const float toggleW = 30.0f;
            const float valueW  = 42.0f;
            const float inGap   = 4.0f;
            const float rowH    = compactCard ? 22.0f : 19.0f;
            const float rowGap  = compactCard ? 3.0f : 2.0f;
            const float colGap  = 8.0f;
            const int   rows    = compactCard ? 4 : PL_STACK_MAX_SLOTS;
            const float rowW    = compactCard
                ? (cw - colGap) * 0.5f : cw;
            const ImGuiIO& io = ImGui::GetIO();
            const bool anyPopup = ImGui::IsPopupOpen(
                nullptr, ImGuiPopupFlags_AnyPopupId
                       | ImGuiPopupFlags_AnyPopupLevel);

            for (int i = 0; i < PL_STACK_MAX_SLOTS; ++i)
            {
                const int col = compactCard ? (i / rows) : 0;
                const int row = compactCard ? (i % rows) : i;
                const float x = rowPos.x
                    + static_cast<float>(col) * (rowW + colGap);
                const float y = rowPos.y
                    + static_cast<float>(row) * (rowH + rowGap);
                const int pid = PL_PARAM_STACK_SLOT_1 + i;
                const int curVal = clampi(offsets[i], PL_STACK_SLOT_OFF,
                                          PL_STACK_SLOT_MAX_ST);
                const bool active = (curVal > PL_STACK_SLOT_OFF);
                if (active)
                    stackLastActiveOffset_[i] = curVal;
                const int shownVal = active ? curVal
                                            : stackLastActiveOffset_[i];
                char tag[8];
                char valueText[16];
                std::snprintf(tag, sizeof(tag), "V%d", i + 1);
                if (active)
                    stackSlotLabel(curVal, valueText, sizeof(valueText));
                else
                    std::snprintf(valueText, sizeof(valueText), "Off");

                ImGui::PushID(pid);

                /* --- V1..V8 On/Off-Toggle --------------------------- */
                ImGui::SetCursorScreenPos(ImVec2(x, y));
                ImGui::InvisibleButton("##tg", ImVec2(toggleW, rowH));
                const bool tgHovered = ImGui::IsItemHovered();
                if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
                {
                    commitParamValue(pid, static_cast<float>(active
                        ? PL_STACK_SLOT_OFF : stackLastActiveOffset_[i]));
                }
                {
                    const ImU32 tgBg = active ? ac(t.emerald, 0.20f)
                                              : t.bgInput;
                    const ImU32 tgBorder = active ? t.emerald
                        : (tgHovered ? t.borderStrong : t.border);
                    panel(dl, ImVec2(x, y),
                          ImVec2(x + toggleW, y + rowH),
                          (tgHovered && !active) ? t.bgHover : tgBg,
                          tgBorder, 2.0f, 1.0f);
                    const float tagFs = 9.5f;
                    const float tagFss = tagFs * 1.28f;
                    const float tagTw = textWidth(tag, tagFs);
                    text(dl, ImVec2(x + (toggleW - tagTw) * 0.5f,
                                    y + (rowH - tagFss) * 0.5f - 0.5f),
                         active ? t.emerald : t.textMuted, tag, tagFs);
                }

                /* --- bipolar Integer-Slider (-24..+24 st, 1-st-Raster) */
                const ImVec2 slMin(x + toggleW + inGap, y);
                const ImVec2 slMax(x + rowW - valueW - inGap, y + rowH);
                const float slW = std::max(12.0f, slMax.x - slMin.x);
                ImGui::SetCursorScreenPos(slMin);
                ImGui::InvisibleButton("##sl", ImVec2(slW, rowH));
                const bool slHovered = ImGui::IsItemHovered();
                const bool slClicked =
                    ImGui::IsItemClicked(ImGuiMouseButton_Left);
                const bool slActive = ImGui::IsItemActive();
                const bool slDouble = slHovered
                    && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                if (ImGui::IsItemActivated())
                    beginParamEdit(pid);
                if (ImGui::IsItemDeactivated())
                    endParamEdit(pid);

                if (slDouble)
                {
                    /* IsItemActivated()/IsItemDeactivated() klammern den
                     * Klick bereits exakt einmal; hier keinen zweiten
                     * Begin/End-Bracket senden. */
                    setParamValue(pid, 0.0f);
                    /* Der noch gehaltene Klick darf den Wert nicht sofort
                     * wieder auf die Cursorposition ziehen. */
                    sliderResetSuppressParam_ = pid;
                }
                else if ((slActive || slClicked)
                         && sliderResetSuppressParam_ != pid)
                {
                    const float t01 = clampf(
                        (io.MousePos.x - slMin.x) / slW, 0.0f, 1.0f);
                    const int nv = clampi(
                        static_cast<int>(std::lround(
                            -24.0 + static_cast<double>(t01) * 48.0)),
                        PL_STACK_SLOT_MIN_ST, PL_STACK_SLOT_MAX_ST);
                    if (nv != curVal)
                        setParamValue(pid, static_cast<float>(nv));
                }

                /* Track, Mittelmarke bei 0 st und bipolarer Fuellstand. */
                {
                    const float cy = y + rowH * 0.5f;
                    const float trackTop = cy - 3.0f;
                    const float trackBot = cy + 3.0f;
                    const float cx = (slMin.x + slMax.x) * 0.5f;
                    const float tx = slMin.x
                        + (slMax.x - slMin.x)
                          * ((static_cast<float>(shownVal)
                              - static_cast<float>(PL_STACK_SLOT_MIN_ST))
                             / 48.0f);
                    panel(dl, ImVec2(slMin.x, trackTop),
                          ImVec2(slMax.x, trackBot), t.bgInput, t.border,
                          2.0f, 1.0f);
                    if (active)
                        dl->AddRectFilled(
                            ImVec2(std::min(cx, tx), trackTop),
                            ImVec2(std::max(cx, tx), trackBot),
                            ac(t.emerald, 0.62f), 1.5f);
                    else
                        dl->AddRectFilled(
                            ImVec2(std::min(cx, tx), trackTop),
                            ImVec2(std::max(cx, tx), trackBot),
                            ac(t.textMuted, 0.28f), 1.5f);
                    dl->AddLine(ImVec2(cx, trackTop - 1.0f),
                                ImVec2(cx, trackBot + 1.0f),
                                ac(t.borderStrong, 0.95f), 1.0f);
                    dl->AddCircleFilled(ImVec2(tx, cy),
                                        active ? 4.0f : 3.2f,
                                        active ? t.emerald
                                               : ac(t.textMuted, 0.75f),
                                        16);
                }

                /* --- Wertbox ---------------------------------------- */
                {
                    const float boxFs = 9.5f;
                    const float boxFss = boxFs * 1.28f;
                    text(dl, ImVec2(x + rowW - valueW + 2.0f,
                                    y + (rowH - boxFss) * 0.5f - 0.5f),
                         active ? t.text : t.textMuted,
                         valueText, boxFs, monoFont());
                }

                /* --- Mausrad: +/-1 st auf der gehoverten Zeile ------ */
                if (!anyPopup && !ImGui::IsAnyItemActive()
                    && io.MouseWheel != 0.0f
                    && ImGui::IsMouseHoveringRect(
                           ImVec2(x, y), ImVec2(x + rowW, y + rowH)))
                {
                    const int delta = (io.MouseWheel > 0.0f) ? 1 : -1;
                    int next = curVal;
                    bool apply = false;
                    if (active)
                    {
                        next = clampi(curVal + delta,
                                      PL_STACK_SLOT_MIN_ST,
                                      PL_STACK_SLOT_MAX_ST);
                        apply = (next != curVal);
                    }
                    else if (delta > 0)
                    {
                        /* Hochscrollen aktiviert den zuletzt benutzten
                         * Offset; runter laesst Off bewusst Off. */
                        next = clampi(stackLastActiveOffset_[i],
                                      PL_STACK_SLOT_MIN_ST,
                                      PL_STACK_SLOT_MAX_ST);
                        apply = true;
                    }
                    if (apply)
                    {
                        commitParamValue(pid, static_cast<float>(next));
                    }
                }

                ImGui::PopID();
            }

            const int totalRows = compactCard ? 4 : PL_STACK_MAX_SLOTS;
            const float usedH = static_cast<float>(totalRows)
                              * (rowH + rowGap) - rowGap;
            /* Hinweistext direkt in die Draw-Liste schreiben (kein
             * ImGui-Item): so entsteht garantiert kein Scrollbalken,
             * auch wenn die Karte exakt aufgeht. */
            {
                const float textY = rowPos.y + usedH + 4.0f;
                const float textFs = 9.5f;
                const float lineH = textFs * 1.28f + 1.0f;
                text(dl, ImVec2(rowPos.x, textY), t.textMuted,
                     "Off = silent. Repeated offsets double a voice "
                     "(e.g. two 0 st).", textFs);
                if (compactCard)
                {
                    text(dl, ImVec2(rowPos.x, textY + lineH), t.textMuted,
                         "Mouse wheel steps 1 st.", textFs);
                    text(dl, ImVec2(rowPos.x, textY + 2.0f * lineH),
                         t.textMuted,
                         "Master Pitch and Pitch-Bend transpose the stack.",
                         textFs);
                }
                else
                {
                    text(dl, ImVec2(rowPos.x, textY + lineH), t.textMuted,
                         "Mouse wheel steps 1 st. Master Pitch and "
                         "Pitch-Bend transpose the stack.", textFs);
                }
            }
        }
        endCard();
        return;
    }

    if (chordMode)
    {
        PL_ChordInfo ci {};
        char sym[32] = {};
        char tones[96] = {};
        ci.valid = haveUi_ && ui_.harmonyMask != 0
                   && ui_.chordRootPc >= 0 && ui_.chordRootPc <= 11;
        ci.held = haveUi_ ? ui_.chordHeld : 0;
        ci.rootPc = haveUi_ ? ui_.chordRootPc : -1;
        ci.bassPc = haveUi_ ? ui_.chordBassPc : -1;
        ci.quality = haveUi_ ? static_cast<PL_ChordQuality>(ui_.chordQuality)
                             : PL_CHORD_NONE;
        ci.pcMask = haveUi_ ? ui_.harmonyMask : 0;
        pl_chord_format_name(&ci, sym, sizeof(sym));
        pl_chord_format_notes(ci.pcMask, ci.rootPc, tones, sizeof(tones));

        const char* badgeText = "WAITING";
        ImU32 badgeCol = ac(t.textMuted, 0.9f);
        if (ci.valid)
        {
            badgeText = ci.held ? "HELD" : "ACTIVE";
            badgeCol = ci.held ? t.amber : t.emerald;
        }

        if (beginCard("##hmA", pos, ImVec2(w1, size.y),
                      "MIDI CHORD DETECTION", t.emerald, badgeText,
                      badgeCol))
        {
            const float cw = cardContentWidth();
            if (compactCard)
            {
                /* 760x640: Schalter und Akkordpanel teilen sich die Hoehe,
                 * damit die Karte ohne Scrollbalken auskommt. */
                ImGui::PushID(PL_PARAM_HARMONY_CHORD_HOLD);
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                drawParamLabel(PL_PARAM_HARMONY_CHORD_HOLD, rowPos, 84.0f);
                static const char* const holdItems[2] = { "Off", "On" };
                int holdCur = (values[PL_PARAM_HARMONY_CHORD_HOLD] > 0.5f)
                                  ? 1 : 0;
                if (segmented("##b", ImVec2(rowPos.x + 88.0f, rowPos.y),
                              ImVec2(std::max(60.0f, cw - 88.0f), 22.0f),
                              holdItems, 2, &holdCur, t.emerald, true))
                    commitParamValue(PL_PARAM_HARMONY_CHORD_HOLD,
                                     holdCur ? 1.0f : 0.0f);
                ImGui::SetCursorScreenPos(
                    ImVec2(rowPos.x, rowPos.y + 24.0f));
                ImGui::PopID();
            }
            else
            {
                drawParamControl(PL_PARAM_HARMONY_CHORD_HOLD, t.emerald, cw);
                ImGui::Spacing();
            }

            /* Live-Akkordsymbol + Akkordtoene. */
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 rp = ImGui::GetCursorScreenPos();
                const float rW = std::max(120.0f,
                                          ImGui::GetContentRegionAvail().x);
                const float rH = compactCard ? 26.0f : 46.0f;
                ImGui::Dummy(ImVec2(rW, rH));
                panel(dl, rp, ImVec2(rp.x + rW, rp.y + rH),
                      t.bgInput, t.border, 3.0f, 1.0f);
                const char* shown = (sym[0] != '\0') ? sym
                                                     : "Play MIDI chord...";
                text(dl, ImVec2(rp.x + 10.0f,
                                rp.y + (compactCard ? 5.0f : 10.0f)),
                     ci.valid ? t.emerald : t.textMuted, shown,
                     compactCard ? 15.0f : 20.0f, monoFont());
                if (ci.valid && tones[0] != '\0')
                    text(dl, ImVec2(rp.x + rW * 0.58f,
                                    rp.y + (compactCard ? 9.0f : 16.0f)),
                         t.textSecond, tones,
                         compactCard ? 8.0f : 10.0f, monoFont());
            }

            /* 12-Noten-Streifen: Akkordtoene, Grundton-Rahmen, Slash-Bass. */
            {
                static const char* const noteNames[12] = {
                    "C", "C#", "D", "Eb", "E", "F",
                    "F#", "G", "Ab", "A", "Bb", "B"
                };
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 stripPos = ImGui::GetCursorScreenPos();
                const float stripW = std::max(120.0f,
                                              ImGui::GetContentRegionAvail().x);
                const float cellH = compactCard ? 16.0f : 24.0f;
                const float cellW = stripW / 12.0f;
                const int rootPc = ci.valid ? ci.rootPc : -1;
                const int bassPc = ci.valid ? ci.bassPc : -1;
                ImGui::Dummy(ImVec2(stripW, cellH));
                for (int i = 0; i < 12; ++i)
                {
                    const bool tone = ci.valid
                        && (ci.pcMask & (uint16_t)(1u << i)) != 0;
                    const bool isRoot = (i == rootPc);
                    const bool isBass = (bassPc >= 0 && i == bassPc
                                         && bassPc != rootPc);
                    const ImVec2 cmin(
                        stripPos.x + static_cast<float>(i) * cellW,
                        stripPos.y);
                    const ImVec2 cmax(cmin.x + cellW - 2.0f, cmin.y + cellH);
                    dl->AddRectFilled(cmin, cmax,
                        tone ? ac(t.emerald, 0.26f) : t.bgInput, 2.0f);
                    dl->AddRect(cmin, cmax,
                        isRoot ? t.emerald : t.border, 2.0f, 0,
                        isRoot ? 1.8f : 1.0f);
                    if (isBass)
                        dl->AddRectFilled(
                            ImVec2(cmin.x + 3.0f, cmax.y - 3.0f),
                            ImVec2(cmax.x - 3.0f, cmax.y - 1.0f), t.cyan);
                    const float tw = textWidth(noteNames[i],
                                               compactCard ? 7.5f : 9.0f,
                                               monoFont());
                    text(dl, ImVec2(cmin.x + (cellW - tw) * 0.5f,
                                    cmin.y + (compactCard ? 2.0f : 4.0f)),
                         tone ? t.emerald : t.textMuted, noteNames[i],
                         compactCard ? 7.5f : 9.0f, monoFont());
                }
            }
            if (!compactCard)
            {
                ImGui::Spacing();
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
                ImGui::TextColored(toVec4(ci.valid ? t.emerald
                                                   : t.textMuted),
                    ci.valid
                        ? (ci.held ? "Held: the last chord stays until the "
                                     "next one starts. Play MIDI to change it."
                                   : "Active: harmony voices follow the "
                                     "played chord around your melody.")
                        : "Play a MIDI chord. The detector waits 20 ms for "
                          "staggered notes, then commits cleanly.");
                ImGui::PopTextWrapPos();
            }
        }
        endCard();
    }
    else if (beginCard("##hmA", pos, ImVec2(w1, size.y), "Key & Scale",
                  t.emerald, scaleMode ? "Active" : "Pitch Mode: Scale",
                  scaleMode ? t.emerald : ac(t.textMuted, 0.75f)))
    {
        const float cw = cardContentWidth();
        drawLabeledCombo("Key", PL_PARAM_HARMONY_KEY, t.emerald, cw);
        drawLabeledCombo("Scale", PL_PARAM_HARMONY_SCALE, t.emerald, cw);

        ImGui::Spacing();
        ImGui::TextColored(toVec4(t.textMuted), "SCALE NOTES");
        {
            static const char* const noteNames[12] = {
                "C", "C#", "D", "Eb", "E", "F",
                "F#", "G", "Ab", "A", "Bb", "B"
            };
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 stripPos = ImGui::GetCursorScreenPos();
            const float stripW = std::max(120.0f,
                                          ImGui::GetContentRegionAvail().x);
            const float cellH = 28.0f;
            const float cellW = stripW / 12.0f;
            ImGui::Dummy(ImVec2(stripW, cellH));
            for (int i = 0; i < 12; ++i)
            {
                const bool scaleTone = (mask & (uint16_t)(1u << i)) != 0;
                const bool isRoot = (i == ((keyNow % 12) + 12) % 12);
                const ImVec2 cmin(stripPos.x + static_cast<float>(i) * cellW,
                                  stripPos.y);
                const ImVec2 cmax(cmin.x + cellW - 2.0f, cmin.y + cellH);
                dl->AddRectFilled(cmin, cmax,
                    scaleTone ? ac(t.emerald, 0.26f) : t.bgInput, 2.0f);
                dl->AddRect(cmin, cmax,
                    isRoot ? t.emerald : t.border, 2.0f, 0,
                    isRoot ? 1.6f : 1.0f);
                const float tw = textWidth(noteNames[i], 9.0f, monoFont());
                text(dl, ImVec2(cmin.x + (cellW - tw) * 0.5f, cmin.y + 6.0f),
                     scaleTone ? t.emerald : t.textMuted, noteNames[i],
                     9.0f, monoFont());
            }
        }
        ImGui::Spacing();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
        ImGui::TextColored(toVec4(scaleMode ? t.emerald : t.textMuted),
            scaleMode ? "Active: harmonies follow the detected voice."
                   : "Select Pitch Mode: Scale to activate the harmony "
                     "voices. Key and scale stay editable for presets.");
        ImGui::PopTextWrapPos();
    }
    if (!chordMode)
        endCard();

    if (beginCard("##hmB", p2, ImVec2(w2, size.y), "Voicing & Feel",
                  t.emerald, nullptr, t.emerald))
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float cw = cardContentWidth();
        const int voicingNow = static_cast<int>(
            values[PL_PARAM_HARMONY_VOICING] + 0.5f);
        drawLabeledCombo("Voicing", PL_PARAM_HARMONY_VOICING,
                         t.emerald, cw);

        /* Row 2: custom slot selector or a compact live role strip. */
        {
            static const int kSlotParams[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
                PL_PARAM_HARMONY_SLOT_1, PL_PARAM_HARMONY_SLOT_2,
                PL_PARAM_HARMONY_SLOT_3, PL_PARAM_HARMONY_SLOT_4,
                PL_PARAM_HARMONY_SLOT_5, PL_PARAM_HARMONY_SLOT_6,
                PL_PARAM_HARMONY_SLOT_7, PL_PARAM_HARMONY_SLOT_8
            };
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            if (voicingNow == PL_HVOICE_CUSTOM_CHOIR)
            {
                /* WP-81d: superkompaktes 2x4-Grid, damit alle acht
                 * Custom-Slots plus Snap/Pull/Avoid ohne Scrollbalken
                 * in die Karte passen. */
                const float helpW = 16.0f;
                const float slotGap = 4.0f;
                const float rowGap = 2.0f;
                const float slotH = 22.0f;
                const float groupW = (cw - helpW - 3.0f * slotGap) / 4.0f;
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                    ImVec2(6.0f, 2.5f));
                for (int i = 0; i < PL_HARMONY_MAX_CUSTOM_SLOTS; ++i)
                {
                    const int line = i / 4;
                    const int col = i % 4;
                    const float x = rowPos.x
                        + static_cast<float>(col) * (groupW + slotGap);
                    const float y = rowPos.y
                        + static_cast<float>(line) * (slotH + rowGap);
                    char tag[8];
                    std::snprintf(tag, sizeof(tag), "V%d", i + 1);
                    text(dl, ImVec2(x, y + 3.0f), t.textSecond,
                         tag, 9.0f);
                    const PL_ParamDesc* d = pl_params_at(kSlotParams[i]);
                    ImGui::PushID(kSlotParams[i]);
                    ImGui::SetCursorScreenPos(ImVec2(x + 16.0f, y));
                    ImGui::SetNextItemWidth(groupW - 16.0f);
                    int cur = static_cast<int>(values[kSlotParams[i]] + 0.5f);
                    if (cur < 0) cur = 0;
                    if (d != nullptr && cur >= d->nChoices)
                        cur = d->nChoices - 1;
                    if (d != nullptr && d->choices != nullptr
                        && ImGui::Combo("##slot", &cur, d->choices,
                                        d->nChoices))
                        commitParamValue(kSlotParams[i],
                                         static_cast<float>(cur));
                    ImGui::PopID();
                }
                ImGui::PopStyleVar();
                helpDotRich("##slotHelp",
                    ImVec2(rowPos.x + cw - helpW + 2.0f, rowPos.y + 2.0f),
                    "Vocal ranges",
                    "Each slot owns a fixed vocal register.",
                    "Bass G1-D3 · Baritone E2-A3 · Tenor A2-F4 · "
                    "Alto F3-D5 · Soprano C4-F6. Follow slots move a third "
                    "or fifth around the melody; Off leaves a slot silent.",
                    "Custom Choir", t.cyan);
                ImGui::SetCursorScreenPos(
                    ImVec2(rowPos.x,
                           rowPos.y + 2.0f * slotH + rowGap));
            }
            else
            {
                char line[320];
                size_t used = 0;
                line[0] = '\0';
                for (int v = 0; v < PL_MAX_VOICES; ++v)
                {
                    const int role = haveUi_
                        ? static_cast<int>(ui_.harmonyRole[v])
                        : static_cast<int>(PL_HROLE_NONE);
                    if (role == PL_HROLE_NONE)
                        continue;
                    const int note = haveUi_ ? ui_.voiceNote[v] : -1;
                    char nm[8] = "--";
                    if (note >= 0 && note <= 127)
                        noteName(note, nm, sizeof(nm));
                    const char* roleShort = pl_harmony_role_short(
                                                static_cast<uint8_t>(role));
                    const char* sep = (used > 0) ? " · " : "";
                    std::snprintf(line + used, sizeof(line) - used,
                                  "%s%s (%s)", sep, roleShort, nm);
                    used = std::strlen(line);
                    if (used + 24 >= sizeof(line))
                        break;
                }
                if (line[0] == '\0')
                    std::snprintf(line, sizeof(line),
                                  "No harmony voices yet - sing a note.");
                /* WP-81d: der Grosschor braucht acht Stimmen; sonst sieht
                 * man sofort, warum nur ein Teil klingt. */
                {
                    const int maxVNow = static_cast<int>(
                        values[PL_PARAM_MAX_VOICES] + 0.5f);
                    if (voicingNow == PL_HVOICE_BIG_CHOIR_8V
                        && maxVNow < 8)
                    {
                        const size_t usedNow = std::strlen(line);
                        std::snprintf(line + usedNow,
                                      sizeof(line) - usedNow,
                                      "  (%d/8 active - raise Max Voices "
                                      "in Voices & Mix)", maxVNow);
                    }
                }
                ImGui::Dummy(ImVec2(cw, kControlH));
                float fs = 9.5f;
                if (textWidth(line, fs) > cw)
                    fs = 8.0f;
                text(dl, ImVec2(rowPos.x, rowPos.y + 7.0f),
                     harmonyActive ? t.emerald : t.textSecond, line, fs);
                ImGui::SetCursorScreenPos(
                    ImVec2(rowPos.x, rowPos.y + kRowPitch));
            }
        }

        drawLabeledSlider("Pitch Snap", PL_PARAM_HARMONY_TRACK,
                          t.emerald, cw, "%.0f %%");
        drawLabeledSlider("Pitch Pull", PL_PARAM_HARMONY_PULL_SEC,
                          t.emerald, cw, "%.2f s");
        drawLabeledSlider("Choir Motion", PL_PARAM_HARMONY_MOTION,
                          t.emerald, cw, "%.0f %%");
        drawParamControl(PL_PARAM_HARMONY_AVOID_LEAD, t.emerald, cw);
    }
    endCard();
    return;
}

END_NAMESPACE_DISTRHO
