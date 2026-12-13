/*
 * PitchLab - DPF Lab UI presets: header/modal actions and preset browser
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

void PitchLabDpfUI::syncActivePresetFromPlugin()
{
    if (plugin == nullptr)
    {
        activePresetName_.clear();
        return;
    }

    activePresetName_ = plugin->uiActivePreset();
    if (!activePresetName_.empty()
        && presetMgr_.findByName(activePresetName_) == nullptr)
        activePresetName_.clear();

    presetModalSelected_ = activePresetIndex();
}

// ---------------------------------------------------------------------------
// WP-94: preset actions
// ---------------------------------------------------------------------------
int PitchLabDpfUI::activePresetIndex() const
{
    if (activePresetName_.empty())
        return -1;
    return presetMgr_.indexOf(activePresetName_);
}

const DpfPreset* PitchLabDpfUI::selectedPreset() const
{
    const std::vector<DpfPreset>& list = presetMgr_.presets();
    if (presetModalSelected_ >= 0
        && presetModalSelected_ < static_cast<int>(list.size()))
        return &list[static_cast<std::size_t>(presetModalSelected_)];
    return nullptr;
}

bool PitchLabDpfUI::isPresetDirty() const
{
    if (activePresetName_.empty())
        return false;

    const DpfPreset* const preset = presetMgr_.findByName(activePresetName_);
    if (preset == nullptr)
        return false;

    const int phaseLock = (plugin != nullptr) ? plugin->uiPhaseLock() : 1;
    if (phaseLock != preset->phaseLockMode)
        return true;

    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        if (d == nullptr)
            continue;
        if (d->type == PL_PARAM_INT || d->type == PL_PARAM_CHOICE
            || d->type == PL_PARAM_BOOL)
        {
            if (std::lround(values[i]) != std::lround(preset->params[i]))
                return true;
        }
        else if (std::fabs(values[i] - preset->params[i]) > 1.0e-4f)
        {
            return true;
        }
    }
    return false;
}

void PitchLabDpfUI::activatePreset(int index)
{
    const std::vector<DpfPreset>& list = presetMgr_.presets();
    if (index < 0 || index >= static_cast<int>(list.size()))
        return;

    /* Copy before applying: a host state callback may refresh/replace the
     * manager list while the parameters are being written. */
    const DpfPreset preset = list[static_cast<std::size_t>(index)];

    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        if (std::fabs(values[i] - preset.params[i]) > 1.0e-6f)
        {
            beginParamEdit(i);
            setParamValue(i, preset.params[i]);
            endParamEdit(i);
        }
    }

    if (plugin != nullptr)
        plugin->uiSetPhaseLock(preset.phaseLockMode);

    activePresetName_ = preset.name;
    presetModalSelected_ = index;
    setState("activePreset", activePresetName_.c_str());
}

void PitchLabDpfUI::saveActivePreset()
{
    if (activePresetName_.empty())
        return;
    const DpfPreset* const preset = presetMgr_.findByName(activePresetName_);
    if (preset == nullptr)
        return;

    const std::string name = preset->name;
    const int phaseLock = (plugin != nullptr) ? plugin->uiPhaseLock()
                                              : preset->phaseLockMode;
    const uint32_t latency = (plugin != nullptr) ? plugin->uiReportedLatency() : 0u;
    double sampleRate = (plugin != nullptr) ? plugin->uiSampleRate() : 48000.0;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;

    DpfPresetMeta meta;
    meta.modifiedUtc = DpfPresetManager::nowUtcIso8601();
    meta.latencySamples = latency;
    meta.latencyMs = 1000.0 * static_cast<double>(latency) / sampleRate;
    meta.sampleRate = sampleRate;

    if (presetMgr_.saveOverwrite(name, values, phaseLock, meta))
    {
        activePresetName_ = name;
        presetModalSelected_ = presetMgr_.indexOf(name);
        setState("activePreset", activePresetName_.c_str());
    }
}

void PitchLabDpfUI::stepPreset(int delta)
{
    const int count = static_cast<int>(presetMgr_.presets().size());
    if (count <= 0)
        return;

    const int current = activePresetIndex();
    int next = 0;
    if (current < 0)
        next = (delta > 0) ? 0 : count - 1;
    else
        next = ((current + delta) % count + count) % count;

    activatePreset(next);
}

void PitchLabDpfUI::openPresetsModal(bool createMode, bool fromPlus)
{
    presetsOpen_ = true;
    presetsJustOpened_ = true;
    presetModalOpenedFromPlus_ = fromPlus;

    if (createMode)
    {
        presetModalSubMode_ = ModalCreate;
        presetNameBuf_[0] = '\0';
        presetModalFocusInput_ = true;
        presetModalSelected_ = activePresetIndex();
    }
    else
    {
        presetModalSubMode_ = ModalNormal;
        presetModalFocusInput_ = false;
        presetModalSelected_ = activePresetIndex();
        if (presetModalSelected_ < 0 && !presetMgr_.presets().empty())
            presetModalSelected_ = 0;
    }
}

// ---------------------------------------------------------------------------
// WP-94: Presets modal
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawPresetsModal()
{
    const Theme& t = theme();
    if (presetsOpen_ && !ImGui::IsPopupOpen("Presets##presetsModal"))
        ImGui::OpenPopup("Presets##presetsModal");

    const bool justOpened = presetsJustOpened_;
    presetsJustOpened_ = false;

    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float mw = std::min(780.0f, disp.x - 40.0f);
    const float mh = std::min(480.0f, disp.y - 40.0f);
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Appearing);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, toVec4(t.bgPanel));
    ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.borderStrong));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 16.0f));

    if (ImGui::BeginPopupModal("Presets##presetsModal", &presetsOpen_,
                               ImGuiWindowFlags_NoResize
                                   | ImGuiWindowFlags_NoMove))
    {
        const int count = static_cast<int>(presetMgr_.presets().size());
        if (presetModalSelected_ >= count)
            presetModalSelected_ = count - 1;
        if (presetModalSelected_ < 0 && count > 0
            && presetModalSubMode_ == ModalNormal)
            presetModalSelected_ = 0;

        const float availW = ImGui::GetContentRegionAvail().x;
        const float contentH = std::max(160.0f,
                                        ImGui::GetContentRegionAvail().y - 8.0f);
        const float leftW = std::max(180.0f, availW * 0.52f - 6.0f);
        const float rightW = std::max(180.0f, availW - leftW - 8.0f);

        /* ---- Left column: sorted preset list ---------------------------- */
        ImGui::BeginChild("##presetListCol", ImVec2(leftW, contentH), false);
        ImGui::TextColored(toVec4(t.cyan), "Presets (%d)", count);
        ImGui::Separator();

        const float listH = std::max(100.0f,
            ImGui::GetContentRegionAvail().y - 4.0f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgInput));
        ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
        ImGui::BeginChild("##presetList", ImVec2(0.0f, listH),
                          ImGuiChildFlags_Borders);
        for (int i = 0; i < count; ++i)
        {
            const DpfPreset& preset = presetMgr_.presets()[static_cast<std::size_t>(i)];
            const bool isSelected = (i == presetModalSelected_);
            const bool isActive = !activePresetName_.empty()
                && DpfPresetManager::equalsIgnoreCase(preset.name,
                                                      activePresetName_);
            ImGui::PushID(i);
            if (ImGui::Selectable(preset.name.c_str(), isSelected,
                                  ImGuiSelectableFlags_AllowDoubleClick))
            {
                presetModalSelected_ = i;
                presetModalSubMode_ = ModalNormal;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                {
                    activatePreset(i);
                    presetsOpen_ = false;
                    presetModalOpenedFromPlus_ = false;
                    ImGui::CloseCurrentPopup();
                }
            }
            if (isActive)
            {
                ImGui::SameLine();
                ImGui::TextColored(toVec4(t.cyan), "[Active]");
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        ImGui::EndChild();

        ImGui::SameLine(0.0f, 8.0f);

        /* ---- Right column ----------------------------------------------- */
        ImGui::BeginChild("##presetInfoCol", ImVec2(rightW, contentH), false);

        const DpfPreset* const sel = selectedPreset();

        if (presetModalSubMode_ == ModalNormal)
        {
            if (sel == nullptr)
            {
                ImGui::TextColored(toVec4(t.textMuted),
                                   "Select a preset to inspect its settings.");
            }
            else
            {
                auto modifiedText = [](const std::string& iso) {
                    if (iso.size() >= 16 && iso[10] == 'T')
                        return iso.substr(0, 10) + " " + iso.substr(11, 5)
                             + " UTC";
                    return iso.empty() ? std::string("unknown") : iso;
                };

                ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgInput));
                ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                                    ImVec2(12.0f, 10.0f));
                ImGui::BeginChild("##presetInfoBox", ImVec2(0.0f, 252.0f),
                                  ImGuiChildFlags_Borders);
                ImGui::TextColored(toVec4(t.cyan), "%s", sel->name.c_str());

                char meta[192];
                std::snprintf(meta, sizeof(meta),
                              "Modified: %s  ·  Latency: %.1f ms (%u smp @ %.1f kHz)",
                              modifiedText(sel->meta.modifiedUtc).c_str(),
                              sel->meta.latencyMs,
                              static_cast<unsigned>(sel->meta.latencySamples),
                              sel->meta.sampleRate / 1000.0);
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(toVec4(t.textMuted), "%s", meta);
                ImGui::PopTextWrapPos();
                ImGui::Separator();

                auto choiceText = [](int index, float value) -> const char* {
                    const PL_ParamDesc* const d = pl_params_at(index);
                    if (d == nullptr || d->type != PL_PARAM_CHOICE)
                        return "-";
                    const long ci = std::lround(value);
                    const char* const label = pl_params_choice_label(
                        static_cast<PL_ParamId>(index), static_cast<int>(ci));
                    return (label != nullptr) ? label : "-";
                };

                char offsetText[32];
                std::snprintf(offsetText, sizeof(offsetText), "%+.2f st",
                              sel->params[PL_PARAM_PITCH_SEMITONES]);
                char dryWetText[32];
                std::snprintf(dryWetText, sizeof(dryWetText), "%.0f %%",
                              sel->params[PL_PARAM_DRY_WET]);
                char humanizeText[32];
                std::snprintf(humanizeText, sizeof(humanizeText), "%.0f %%",
                              sel->params[PL_PARAM_HUMANIZE_AMOUNT]);
                char rangeText[48];
                std::snprintf(rangeText, sizeof(rangeText), "%.0f - %.0f Hz",
                              sel->params[PL_PARAM_PITCH_MIN_HZ],
                              sel->params[PL_PARAM_PITCH_MAX_HZ]);

                struct Fact
                {
                    const char* key;
                    const char* value;
                };
                const Fact facts[8] = {
                    { "Pitch Mode", choiceText(PL_PARAM_PITCH_SOURCE,
                                               sel->params[PL_PARAM_PITCH_SOURCE]) },
                    { "Offset", offsetText },
                    { "Pitch Engine", choiceText(PL_PARAM_ENGINE_MOTOR,
                                                 sel->params[PL_PARAM_ENGINE_MOTOR]) },
                    { "Formant", choiceText(PL_PARAM_FORMANT_MODE,
                                            sel->params[PL_PARAM_FORMANT_MODE]) },
                    { "Beatbox Bypass", choiceText(PL_PARAM_BEATBOX_BYPASS,
                                                   sel->params[PL_PARAM_BEATBOX_BYPASS]) },
                    { "Dry/Wet", dryWetText },
                    { "Humanize", humanizeText },
                    { "Pitch Range", rangeText },
                };

                if (ImGui::BeginTable("##presetFacts", 2,
                        ImGuiTableFlags_SizingStretchProp))
                {
                    ImGui::TableSetupColumn("##factKey",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            112.0f);
                    ImGui::TableSetupColumn("##factValue",
                                            ImGuiTableColumnFlags_WidthStretch);
                    for (const Fact& fact : facts)
                    {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextColored(toVec4(t.textMuted), "%s", fact.key);
                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextColored(toVec4(t.text), "%s", fact.value);
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(2);

                ImGui::Dummy(ImVec2(0.0f, 4.0f));
                const bool hasSelection = (sel != nullptr);

                if (!hasSelection) ImGui::BeginDisabled();
                if (ImGui::Button("OK"))
                {
                    activatePreset(presetModalSelected_);
                    presetsOpen_ = false;
                    presetModalOpenedFromPlus_ = false;
                    ImGui::CloseCurrentPopup();
                }
                if (!hasSelection) ImGui::EndDisabled();

                ImGui::SameLine();
                if (ImGui::Button("New Preset"))
                {
                    presetModalSubMode_ = ModalCreate;
                    presetNameBuf_[0] = '\0';
                    presetModalFocusInput_ = true;
                    presetModalOpenedFromPlus_ = false;
                }

                ImGui::SameLine();
                if (!hasSelection) ImGui::BeginDisabled();
                if (ImGui::Button("Rename"))
                {
                    presetModalSubMode_ = ModalRename;
                    std::snprintf(presetNameBuf_, sizeof(presetNameBuf_), "%s",
                                  sel->name.c_str());
                    presetModalFocusInput_ = true;
                    presetModalOpenedFromPlus_ = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Duplicate"))
                {
                    std::string newName;
                    if (presetMgr_.duplicatePreset(sel->name, &newName))
                        presetModalSelected_ = presetMgr_.indexOf(newName);
                }
                ImGui::SameLine();
                if (ImGui::Button("Delete"))
                {
                    const std::string deleted = sel->name;
                    if (presetMgr_.deletePreset(deleted))
                    {
                        if (DpfPresetManager::equalsIgnoreCase(activePresetName_,
                                                               deleted))
                        {
                            activePresetName_.clear();
                            setState("activePreset", "");
                        }
                        const int remain =
                            static_cast<int>(presetMgr_.presets().size());
                        presetModalSelected_ = (remain > 0)
                            ? clampi(presetModalSelected_, 0, remain - 1)
                            : -1;
                    }
                }
                if (!hasSelection) ImGui::EndDisabled();
            }
        }
        else
        {
            const bool creating = (presetModalSubMode_ == ModalCreate);
            ImGui::TextColored(toVec4(t.cyan), "%s",
                               creating ? "Create New Preset" : "Rename Preset");

            if (presetModalFocusInput_)
            {
                ImGui::SetKeyboardFocusHere();
                presetModalFocusInput_ = false;
            }

            const bool enter = ImGui::InputText("##presetNameInput",
                                                presetNameBuf_,
                                                sizeof(presetNameBuf_),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
            const std::string trimmed = DpfPresetManager::trim(presetNameBuf_);
            const bool empty = trimmed.empty();
            const bool exists = !empty
                && presetMgr_.nameExistsCaseInsensitive(trimmed);
            const bool valid = !empty && !exists;

            if (exists)
                ImGui::TextColored(toVec4(t.rose),
                                   "A preset with this name already exists.");
            else if (empty)
                ImGui::TextColored(toVec4(t.textMuted),
                                   "Enter a non-empty preset name.");
            else
                ImGui::TextColored(toVec4(t.emerald), "Name is available.");

            bool doOk = (enter && valid);
            if (!valid) ImGui::BeginDisabled();
            if (ImGui::Button("OK")) doOk = true;
            if (!valid) ImGui::EndDisabled();
            ImGui::SameLine();
            bool doCancel = ImGui::Button("Cancel");

            if (doCancel)
            {
                if (presetModalOpenedFromPlus_)
                {
                    presetsOpen_ = false;
                    presetModalOpenedFromPlus_ = false;
                    ImGui::CloseCurrentPopup();
                }
                else
                    presetModalSubMode_ = ModalNormal;
            }
            else if (doOk && valid)
            {
                if (creating)
                {
                    const uint32_t latency = (plugin != nullptr)
                        ? plugin->uiReportedLatency() : 0u;
                    double sampleRate = (plugin != nullptr)
                        ? plugin->uiSampleRate() : 48000.0;
                    if (!(sampleRate > 0.0))
                        sampleRate = 48000.0;

                    DpfPresetMeta meta;
                    meta.modifiedUtc = DpfPresetManager::nowUtcIso8601();
                    meta.latencySamples = latency;
                    meta.latencyMs = 1000.0 * static_cast<double>(latency)
                                   / sampleRate;
                    meta.sampleRate = sampleRate;

                    const int phaseLock = (plugin != nullptr)
                        ? plugin->uiPhaseLock() : 1;
                    if (presetMgr_.saveAs(trimmed, values, phaseLock, meta))
                    {
                        activePresetName_ = trimmed;
                        setState("activePreset", activePresetName_.c_str());
                        presetModalSelected_ = presetMgr_.indexOf(trimmed);
                        if (presetModalOpenedFromPlus_)
                        {
                            presetsOpen_ = false;
                            presetModalOpenedFromPlus_ = false;
                            ImGui::CloseCurrentPopup();
                        }
                        else
                            presetModalSubMode_ = ModalNormal;
                    }
                }
                else if (sel != nullptr)
                {
                    const std::string oldName = sel->name;
                    if (presetMgr_.renamePreset(oldName, trimmed))
                    {
                        if (DpfPresetManager::equalsIgnoreCase(
                                activePresetName_, oldName))
                        {
                            activePresetName_ = trimmed;
                            setState("activePreset", activePresetName_.c_str());
                        }
                        presetModalSelected_ = presetMgr_.indexOf(trimmed);
                        presetModalSubMode_ = ModalNormal;
                    }
                }
            }
        }

        ImGui::EndChild();

        /* ---- Close guard ------------------------------------------------ */
        const ImVec2 wpos = ImGui::GetWindowPos();
        const ImVec2 wsize = ImGui::GetWindowSize();
        const bool clickedOutside =
            !justOpened
            && presetModalSubMode_ == ModalNormal
            && (ImGui::IsMouseClicked(ImGuiMouseButton_Left)
                || ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            && !ImGui::IsMouseHoveringRect(
                   wpos, ImVec2(wpos.x + wsize.x, wpos.y + wsize.y), false);
        const bool escaped = ImGui::IsKeyPressed(ImGuiKey_Escape);
        bool escapedHandled = false;
        if (escaped && presetModalSubMode_ != ModalNormal)
        {
            escapedHandled = true;
            if (presetModalOpenedFromPlus_)
            {
                presetsOpen_ = false;
                presetModalOpenedFromPlus_ = false;
                ImGui::CloseCurrentPopup();
            }
            else
                presetModalSubMode_ = ModalNormal;
        }

        if (!presetsOpen_ || clickedOutside
            || (escaped && !escapedHandled))
        {
            presetsOpen_ = false;
            presetModalOpenedFromPlus_ = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

END_NAMESPACE_DISTRHO
