/*
 * PitchLab - DPF Lab UI implementation (Package I, Step 2).
 */
#include "PitchLabDpfUI.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "DistrhoUI.hpp"
#include "OpenGL.hpp"
#include "imgui_impl_opengl3.h"

#include "DpfUiStyle.hpp"
#include "pl_beatbox_sep.h"
#include "pl_buildinfo.h"
#include "pl_params.h"

START_NAMESPACE_DISTRHO

using namespace pldpf;

namespace {

/* Unified spacing scale (window -> band -> card). */
constexpr float kOuterPad   = 10.0f;
constexpr float kSectionGap = 8.0f;
constexpr float kBandPadX   = 12.0f;
constexpr float kBandPadY   = 8.0f;
constexpr float kCardPadX   = 14.0f;
constexpr float kCardPadY   = 10.0f;

bool isOneOf(int v, int a, int b) { return v == a || v == b; }

float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

const char* tabName(int tab)
{
    switch (tab)
    {
    case 0: return "Engine";
    case 1: return "Formant & Beatbox";
    case 2: return "Voices & Mix";
    case 3: return "MIDI & Expr";
    case 4: return "Detection";
    default: return "Engine";
    }
}

const char* tabHelpSummary(int tab)
{
    switch (tab)
    {
    case 0: return "Pitch engine, FFT window, Multi-Res and phase-lock.";
    case 1: return "Formant stage, LPC depth and beatbox pre-processing.";
    case 2: return "Pitch mode, voice pool, glide and stereo mix.";
    case 3: return "MIDI expression, aftertouch and audio-to-MIDI.";
    default: return "Pitch detection, gating and tracking.";
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------
PitchLabDpfUI::PitchLabDpfUI()
    : UI(DISTRHO_UI_DEFAULT_WIDTH, DISTRHO_UI_DEFAULT_HEIGHT)
{
    setGeometryConstraints(760, 640, false, false);

    IMGUI_CHECKVERSION();
    context = ImGui::CreateContext();
    ImGui::SetCurrentContext(context);

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.DisplaySize = ImVec2(static_cast<float>(DISTRHO_UI_DEFAULT_WIDTH),
                            static_cast<float>(DISTRHO_UI_DEFAULT_HEIGHT));

    loadFonts();
    applyStyle();

    ImGui_ImplOpenGL3_Init("#version 150");

    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        values[i] = (d != nullptr) ? static_cast<float>(d->def) : 0.0f;
    }

    lastFrameTime = nowSeconds();
    lastRepaintTime_ = lastFrameTime;
    fetchPlugin();
}

PitchLabDpfUI::~PitchLabDpfUI()
{
    if (frameTimerRegistered_)
    {
        getWindow().removeIdleCallback(&frameTimer_);
        frameTimerRegistered_ = false;
    }

    if (plugin != nullptr)
        plugin->telemetry().setUiVisible(false);

    if (context != nullptr)
    {
        ImGui::SetCurrentContext(context);
        ImGui_ImplOpenGL3_Shutdown();
        ImGui::DestroyContext(context);
        context = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Plugin binding
// ---------------------------------------------------------------------------
void PitchLabDpfUI::fetchPlugin()
{
    if (plugin != nullptr)
        return;
    plugin = static_cast<PitchLabDpfPlugin*>(getPluginInstancePointer());
    if (plugin != nullptr)
    {
        plugin->telemetry().setUiVisible(true);
        syncFromPlugin();
    }
}

void PitchLabDpfUI::syncFromPlugin()
{
    if (plugin == nullptr)
        return;
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
        values[i] = plugin->uiParameterValue(static_cast<uint32_t>(i));
}

double PitchLabDpfUI::nowSeconds() const
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// DpfVizHost
// ---------------------------------------------------------------------------
const DpfTelemetryBridge* PitchLabDpfUI::vizTelemetry() const
{
    return (plugin != nullptr) ? &plugin->telemetry() : nullptr;
}

double PitchLabDpfUI::vizSampleRate() const
{
    return (plugin != nullptr) ? plugin->uiSampleRate() : 48000.0;
}

float PitchLabDpfUI::vizParam(int index) const
{
    if (index < 0 || index >= PL_PARAM_COUNT)
        return 0.0f;
    return values[index];
}

void PitchLabDpfUI::vizSetParam(int index, float value)
{
    setParamValue(index, value);
}

void PitchLabDpfUI::vizBeginEdit(int index) { beginParamEdit(index); }
void PitchLabDpfUI::vizEndEdit(int index)   { endParamEdit(index); }

void PitchLabDpfUI::vizPreviewNote(int note, bool on)
{
    if (plugin != nullptr)
        plugin->telemetry().pushPreviewNote(note, on);
}

// ---------------------------------------------------------------------------
// Parameter helpers
// ---------------------------------------------------------------------------
bool PitchLabDpfUI::isStructural(int index) const
{
    switch (index)
    {
    case PL_PARAM_ENGINE_MOTOR:
    case PL_PARAM_FFT_SIZE:
    case PL_PARAM_OVERSAMPLING:
    case PL_PARAM_PSYNC_WINDOW_MS:
    case PL_PARAM_MULTIRES_SHORT_FFT:
    case PL_PARAM_BEATBOX_BYPASS:
        return true;
    default:
        return false;
    }
}

bool PitchLabDpfUI::isSwapParam(int index) const
{
    return isStructural(index);
}

void PitchLabDpfUI::flashSwap()
{
    swapFlashUntil_ = nowSeconds() + 0.9;
}

void PitchLabDpfUI::setParamValue(int index, float value)
{
    if (index < 0 || index >= PL_PARAM_COUNT)
        return;
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return;
    if (value < static_cast<float>(d->min)) value = static_cast<float>(d->min);
    if (value > static_cast<float>(d->max)) value = static_cast<float>(d->max);
    if (values[index] != value && isStructural(index))
        flashSwap();
    values[index] = value;
    setParameterValue(static_cast<uint32_t>(index), value);
}

void PitchLabDpfUI::beginParamEdit(int index)
{
    if (index >= 0 && index < PL_PARAM_COUNT)
        editParameter(static_cast<uint32_t>(index), true);
}

void PitchLabDpfUI::endParamEdit(int index)
{
    if (index >= 0 && index < PL_PARAM_COUNT)
        editParameter(static_cast<uint32_t>(index), false);
}

bool PitchLabDpfUI::paramEnabled(int index) const
{
    const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
    const int source = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
    const int ref = static_cast<int>(values[PL_PARAM_PITCH_REFERENCE] + 0.5f);
    const int fMode = static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
    const int midiOut = values[PL_PARAM_MIDI_OUT_ENABLED] > 0.5f ? 1 : 0;

    switch (index)
    {
    case PL_PARAM_FFT_SIZE:
    case PL_PARAM_OVERSAMPLING:
        return isOneOf(motor, 0, 4);
    case PL_PARAM_PSYNC_WINDOW_MS:
        return motor == 2;
    case PL_PARAM_MULTIRES_SHORT_FFT:
    case PL_PARAM_MULTIRES_SPLIT_HZ:
        return motor == 4;
    case PL_PARAM_FORMANT_MODEL:
        return fMode == 1 && motor != 0;
    case PL_PARAM_FORMANT_SHIFT:
    case PL_PARAM_FORMANT_MIX:
    case PL_PARAM_LPC_ORDER:
        return fMode != 0;
    case PL_PARAM_PITCH_REFERENCE:
        return isOneOf(source, 2, 3);
    case PL_PARAM_FIXED_REFERENCE_NOTE:
        return isOneOf(source, 2, 3) && ref == 2;
    case PL_PARAM_MAX_VOICES:
    case PL_PARAM_SPREAD:
        return source == 3;
    case PL_PARAM_VELOCITY_DEPTH:
        return isOneOf(source, 2, 3);
    case PL_PARAM_BEND_RANGE:
    case PL_PARAM_VELOCITY_FLOOR:
    case PL_PARAM_VELOCITY_CEILING:
        return midiOut != 0;
    default:
        return true;
    }
}

const char* PitchLabDpfUI::choiceLabel(int index) const
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return "-";
    const int cur = static_cast<int>(values[index] + 0.5f);
    const char* s = pl_params_choice_label(static_cast<PL_ParamId>(index), cur);
    return (s != nullptr) ? s : "-";
}

// ---------------------------------------------------------------------------
// Parameter widgets
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawParamLabel(int index, ImVec2 rowPos, float labelWidth)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return;
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float labelSize = (labelWidth < 180.0f) ? 9.3f : 10.8f;
    const bool swap = isSwapParam(index);
    const float reserve = swap ? 58.0f : 24.0f;
    const float labelClip = std::max(40.0f, labelWidth - reserve);
    const float tw = std::min(textWidth(d->label, labelSize), labelClip);

    dl->PushClipRect(rowPos, ImVec2(rowPos.x + labelClip, rowPos.y + 30.0f), true);
    text(dl, ImVec2(rowPos.x, rowPos.y + 7.0f), t.textSecond, d->label, labelSize);
    dl->PopClipRect();

    char id[32];
    std::snprintf(id, sizeof(id), "##ph%d", index);
    helpDot(id, ImVec2(rowPos.x + tw + 4.0f, rowPos.y + 4.0f),
            (d->doc != nullptr) ? d->doc : "");
    if (swap)
    {
        const ImVec2 bmin(rowPos.x + labelWidth - 36.0f, rowPos.y + 6.0f);
        badge(dl, bmin, "SWAP", t.amber, ac(t.amber, 0.14f), ac(t.amber, 0.5f),
              16.0f);
    }
}

void PitchLabDpfUI::drawLabeledSlider(const char* label, int index, ImU32 color,
                                      float width, const char* fmt)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return;
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool en = paramEnabled(index);
    if (!en) ImGui::BeginDisabled();

    ImGui::PushID(index);
    const ImVec2 rowPos = ImGui::GetCursorScreenPos();
    const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
    const float gap = 8.0f;
    const float boxW = 74.0f;
    const float controlX = rowPos.x + labelW + gap;
    const float controlW = std::max(50.0f, width - labelW - gap - boxW - 6.0f);
    drawParamLabel(index, rowPos, labelW);

    char shown[48] = {};
    ImGui::SetCursorScreenPos(ImVec2(controlX, rowPos.y));
    ImGui::SetNextItemWidth(controlW);
    if (d->type == PL_PARAM_INT)
    {
        int v = static_cast<int>(std::lround(values[index]));
        if (ImGui::SliderInt("##v", &v, static_cast<int>(d->min),
                             static_cast<int>(d->max), ""))
        {
            setParamValue(index, static_cast<float>(v));
        }
        if (index == PL_PARAM_FIXED_REFERENCE_NOTE)
        {
            char nm[8];
            noteName(v, nm, sizeof(nm));
            std::snprintf(shown, sizeof(shown), "%s (%d)", nm, v);
        }
        else
            std::snprintf(shown, sizeof(shown), "%d", v);
    }
    else
    {
        float v = values[index];
        if (ImGui::SliderFloat("##v", &v, static_cast<float>(d->min),
                               static_cast<float>(d->max), ""))
        {
            setParamValue(index, v);
        }
        if (fmt != nullptr)
            std::snprintf(shown, sizeof(shown), fmt, v);
        else if (d->unit != nullptr && d->unit[0] != '\0')
            std::snprintf(shown, sizeof(shown), "%.2f %s", v, d->unit);
        else
            std::snprintf(shown, sizeof(shown), "%.2f", v);
    }
    if (ImGui::IsItemActivated())
        beginParamEdit(index);
    if (ImGui::IsItemDeactivatedAfterEdit())
        endParamEdit(index);

    /* Separate value box, like the HTML prototype. */
    const ImVec2 bmin(controlX + controlW + 6.0f, rowPos.y);
    const ImVec2 bmax(bmin.x + boxW, bmin.y + 26.0f);
    panel(dl, bmin, bmax, t.bgInput,
          en ? t.border : ac(t.border, 0.5f), 3.0f, 1.0f);
    const float fs = 9.5f;
    const float tw = textWidth(shown, fs, monoFont());
    text(dl, ImVec2(bmin.x + (boxW - tw) * 0.5f, bmin.y + 6.0f),
         en ? t.text : ac(t.text, 0.36f), shown, fs, monoFont());

    ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 31.0f));
    (void)color;
    (void)label;
    ImGui::PopID();
    if (!en) ImGui::EndDisabled();
}

void PitchLabDpfUI::drawLabeledSegmented(const char* label, int index,
                                         ImU32 color, float width,
                                         const char* const* items,
                                         int itemCount)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr || d->choices == nullptr || d->nChoices <= 0)
        return;
    /* Optional short label set (e.g. narrow windows) with the same indices. */
    const char* const* const texts = (items != nullptr) ? items : d->choices;
    const int count = (itemCount > 0) ? itemCount : d->nChoices;
    const bool en = paramEnabled(index);
    if (!en) ImGui::BeginDisabled();

    ImGui::PushID(index);
    const ImVec2 rowPos = ImGui::GetCursorScreenPos();
    const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
    const float gap = 8.0f;
    const float controlX = rowPos.x + labelW + gap;
    const float controlW = std::max(60.0f, width - labelW - gap);
    drawParamLabel(index, rowPos, labelW);

    int cur = static_cast<int>(values[index] + 0.5f);
    if (cur < 0) cur = 0;
    if (cur >= count) cur = count - 1;
    if (segmented("##seg", ImVec2(controlX, rowPos.y),
                  ImVec2(controlW, 26.0f), texts, count,
                  &cur, color, en))
    {
        setParamValue(index, static_cast<float>(cur));
    }
    ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 31.0f));
    (void)label;
    ImGui::PopID();
    if (!en) ImGui::EndDisabled();
}

void PitchLabDpfUI::drawLabeledCombo(const char* label, int index, ImU32 color,
                                     float width)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr || d->choices == nullptr || d->nChoices <= 0)
        return;
    const bool en = paramEnabled(index);
    if (!en) ImGui::BeginDisabled();

    ImGui::PushID(index);
    const ImVec2 rowPos = ImGui::GetCursorScreenPos();
    const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
    const float gap = 8.0f;
    const float controlX = rowPos.x + labelW + gap;
    const float controlW = std::max(80.0f, width - labelW - gap);
    drawParamLabel(index, rowPos, labelW);

    ImGui::SetCursorScreenPos(ImVec2(controlX, rowPos.y));
    ImGui::SetNextItemWidth(controlW);
    int cur = static_cast<int>(values[index] + 0.5f);
    if (cur < 0) cur = 0;
    if (cur >= d->nChoices) cur = d->nChoices - 1;
    if (ImGui::Combo("##c", &cur, d->choices, d->nChoices))
        setParamValue(index, static_cast<float>(cur));
    ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 31.0f));
    (void)color;
    (void)label;
    ImGui::PopID();
    if (!en) ImGui::EndDisabled();
}

void PitchLabDpfUI::drawParamControl(int index, ImU32 color, float width)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return;

    if (d->type == PL_PARAM_CHOICE)
    {
        bool shortLabels = true;
        float maxLabelPx = 0.0f;
        for (int i = 0; i < d->nChoices; ++i)
        {
            const char* const s = (d->choices != nullptr) ? d->choices[i] : nullptr;
            if (s == nullptr || std::strlen(s) > 10)
            {
                shortLabels = false;
                break;
            }
            maxLabelPx = std::max(maxLabelPx, textWidth(s, 8.0f));
        }
        const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
        const float cellW = (width - labelW - 8.0f)
                          / static_cast<float>(std::max(1, d->nChoices));
        const bool fits = (maxLabelPx <= cellW - 4.0f);
        if (d->nChoices <= 4 && shortLabels && fits)
            drawLabeledSegmented(d->label, index, color, width);
        else
            drawLabeledCombo(d->label, index, color, width);
        return;
    }

    if (d->type == PL_PARAM_BOOL)
    {
        const bool en = paramEnabled(index);
        if (!en) ImGui::BeginDisabled();
        ImGui::PushID(index);
        const ImVec2 rowPos = ImGui::GetCursorScreenPos();
        const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
        const float gap = 8.0f;
        const float controlX = rowPos.x + labelW + gap;
        const float controlW = std::max(60.0f, width - labelW - gap);
        drawParamLabel(index, rowPos, labelW);
        const char* items[2] = { "Off", "On" };
        int cur = values[index] > 0.5f ? 1 : 0;
        if (segmented("##b", ImVec2(controlX, rowPos.y),
                      ImVec2(controlW, 26.0f), items, 2, &cur, color, en))
            setParamValue(index, cur ? 1.0f : 0.0f);
        ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 31.0f));
        ImGui::PopID();
        if (!en) ImGui::EndDisabled();
        return;
    }

    drawLabeledSlider(d->label, index, color, width);
}

void PitchLabDpfUI::drawMotorCombo(float width)
{
    drawLabeledCombo("Pitch Engine", PL_PARAM_ENGINE_MOTOR, theme().cyan, width);
}

// ---------------------------------------------------------------------------
// Card container
// ---------------------------------------------------------------------------
bool PitchLabDpfUI::beginCard(const char* id, ImVec2 pos, ImVec2 size,
                              const char* title, ImU32 ledColor,
                              const char* badgeText, ImU32 badgeColor)
{
    const Theme& t = theme();
    ImGui::SetCursorScreenPos(pos);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgPanel));
    ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(kCardPadX, kCardPadY));
    const bool open = ImGui::BeginChild(id, size, true, 0);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 wsz = ImGui::GetWindowSize();

    char upper[160];
    size_t u = 0;
    for (; title != nullptr && title[u] != '\0' && u + 1 < sizeof(upper); ++u)
        upper[u] = static_cast<char>(std::toupper(static_cast<unsigned char>(title[u])));
    upper[u] = '\0';

    const bool hasBadge = (badgeText != nullptr && badgeText[0] != '\0');
    const float badgeW = hasBadge
        ? textWidth(badgeText, 10.5f, monoFont()) + 10.0f : 0.0f;

    /* Fixed title row, clipped clear of the badge and the header separator. */
    dl->PushClipRect(wp, ImVec2(wp.x + wsz.x - (hasBadge ? badgeW + 22.0f : 14.0f),
                                wp.y + 34.0f), false);
    led(dl, ImVec2(wp.x + kCardPadX + 3.5f, wp.y + 18.0f), 3.4f, ledColor, true);
    text(dl, ImVec2(wp.x + 26.0f, wp.y + 10.0f), t.text, upper, 13.0f);
    dl->PopClipRect();
    if (hasBadge)
    {
        badge(dl, ImVec2(wp.x + wsz.x - badgeW - kCardPadX, wp.y + 9.0f),
              badgeText, badgeColor, ac(badgeColor, 0.14f),
              ac(badgeColor, 0.50f), 18.0f);
    }

    /* Subtle header separator inside the card. */
    dl->AddLine(ImVec2(wp.x + kCardPadX, wp.y + 34.0f),
                ImVec2(wp.x + wsz.x - kCardPadX, wp.y + 34.0f),
                ac(t.border, 0.55f), 1.0f);

    /* Scroll-aware local position: the title stays fixed, the parameter
     * rows can scroll inside short deck cards. */
    ImGui::SetCursorPos(ImVec2(kCardPadX, 42.0f));
    return open;
}

void PitchLabDpfUI::endCard()
{
    ImGui::EndChild();
}

// ---------------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawHeader(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgPanel, t.border,
          3.0f, 1.0f);

    /* Brand. */
    const ImVec2 mark(pos.x + kBandPadX, pos.y + 10.0f);
    panel(dl, mark, ImVec2(mark.x + 28.0f, mark.y + 28.0f), ac(t.cyan, 0.12f),
          t.cyan, 3.0f, 1.0f);
    text(dl, ImVec2(mark.x + 8.0f, mark.y + 7.0f), t.cyan, "PL", 12.0f, monoFont());
    text(dl, ImVec2(mark.x + 38.0f, pos.y + 8.0f), t.text, "PitchLab", 15.0f);
    text(dl, ImVec2(mark.x + 38.0f, pos.y + 27.0f), t.textSecond,
         "Modular Realtime Pitch & Harmonizer Lab", 10.0f);

    const double sr = (plugin != nullptr) ? plugin->uiSampleRate() : 48000.0;
    const uint32_t lat = (plugin != nullptr) ? plugin->uiReportedLatency() : 0u;
    const double totalMs = (sr > 0.0) ? (1000.0 * static_cast<double>(lat) / sr) : 0.0;
    const int bb = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
    const int bbSmp = (bb > 0) ? pl_beatbox_sep_nominal_latency(sr) : 0;
    const double bbMs = (sr > 0.0) ? (1000.0 * static_cast<double>(bbSmp) / sr) : 0.0;
    const double engMs = std::max(0.0, totalMs - bbMs);

    char srTxt[48];
    char latTxt[128];
    char latSub[96];
    std::snprintf(srTxt, sizeof(srTxt), "SR %.1f kHz", sr / 1000.0);
    std::snprintf(latTxt, sizeof(latTxt), "Latency %.1f ms", totalMs);
    std::snprintf(latSub, sizeof(latSub), "(eng %.1f + bb %.1f ms)", engMs, bbMs);

    const float rightX = pos.x + size.x - kBandPadX;
    float x = rightX;

    if (size.x > 900.0f)
    {
        char build[96];
        std::snprintf(build, sizeof(build), "v%s · %.8s%s", PL_BUILD_VERSION,
                      PL_BUILD_GIT_HASH, PL_BUILD_GIT_DIRTY ? " dirty" : "");
        textRight(dl, ImVec2(rightX, pos.y + 19.0f), t.textMuted, build, 9.5f,
                  monoFont());
        x = rightX - textWidth(build, 9.5f, monoFont()) - 14.0f;
    }

    /* Stereo OUT mini meter (peak is mono; draw both bars). */
    {
        const float peak = (plugin != nullptr)
            ? clampf(plugin->telemetry().getPeakOut(), 0.0f, 1.0f) : 0.0f;
        const float mw = 52.0f;
        text(dl, ImVec2(x - mw, pos.y + 9.0f), t.textMuted, "OUT", 9.0f, monoFont());
        meter(dl, ImVec2(x - mw, pos.y + 23.0f), ImVec2(x - mw + mw - 2.0f, pos.y + 29.0f),
              peak, t.emerald, t.bgInput, false);
        meter(dl, ImVec2(x - mw, pos.y + 31.0f), ImVec2(x - mw + mw - 2.0f, pos.y + 37.0f),
              peak, t.emerald, t.bgInput, false);
        x -= mw + 12.0f;
    }

    /* SWAP 15 ms flash. */
    if (nowSeconds() < swapFlashUntil_)
    {
        const float a = 0.55f + 0.45f * static_cast<float>(
            0.5 + 0.5 * std::sin(nowSeconds() * 22.0));
        const float bw = textWidth("SWAP 15 ms", 10.5f, monoFont()) + 10.0f;
        const ImVec2 bmin(x - bw, pos.y + 13.0f);
        badge(dl, bmin, "SWAP 15 ms", ac(t.amber, a), ac(t.amber, 0.16f),
              ac(t.amber, 0.55f), 22.0f);
        x -= bw + 8.0f;
    }

    /* Latency pill: 32 px high so the two text rows have 4 px breathing room. */
    {
        const float w = std::max(textWidth(latTxt, 10.5f, monoFont()),
                                 textWidth(latSub, 9.0f, monoFont())) + 20.0f;
        const ImVec2 p(x - w, pos.y + 8.0f);
        panel(dl, p, ImVec2(p.x + w, p.y + 32.0f), t.bgInput, t.border, 2.0f, 1.0f);
        text(dl, ImVec2(p.x + 10.0f, p.y + 4.0f), t.text, latTxt, 10.5f,
             monoFont());
        text(dl, ImVec2(p.x + 10.0f, p.y + 18.0f), t.textMuted, latSub, 9.0f,
             monoFont());
        x -= w + 8.0f;
    }

    /* Sample-rate pill. */
    {
        const float w = textWidth(srTxt, 10.5f, monoFont()) + 20.0f;
        const ImVec2 p(x - w, pos.y + 12.0f);
        panel(dl, p, ImVec2(p.x + w, p.y + 24.0f), t.bgInput, t.border, 2.0f, 1.0f);
        text(dl, ImVec2(p.x + 10.0f, p.y + 6.0f), t.textSecond, srTxt, 10.5f,
             monoFont());
    }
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

    static const char* const titles[6] = {
        "1. Input & Detect", "2. Beatbox Pre", "3. Pitch & Voices",
        "4. Pitch Engine", "5. Formant", "6. Mix & Out"
    };
    static const char* const titlesShort[6] = {
        "1. In", "2. Beat", "3. Pitch", "4. Engine", "5. Form", "6. Mix"
    };
    static const ImU32 colors[6] = {
        IM_COL32(0x22, 0xD3, 0xEE, 255), IM_COL32(0xF5, 0x9E, 0x0B, 255),
        IM_COL32(0x34, 0xD3, 0x99, 255), IM_COL32(0x22, 0xD3, 0xEE, 255),
        IM_COL32(0xD9, 0x46, 0xEF, 255), IM_COL32(0x34, 0xD3, 0x99, 255)
    };
    static const int targets[6] = {
        DeckDetection, DeckFormant, DeckVoices, DeckEngine, DeckFormant, DeckVoices
    };

    const float gap = 6.0f;
    const float innerX = pos.x + 6.0f;
    const float innerW = size.x - 12.0f;
    const float cardW = (innerW - 5.0f * gap) / 6.0f;
    const float cardH = size.y - 12.0f;
    const bool compactChain = size.x < 900.0f;

    char v0[32], s0[64], v1[32], s1[64], v2[40], s2[64];
    char v3[40], s3[64], v4[40], s4[64], v5[32], s5[64];
    char nm[8];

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
        std::snprintf(v2, sizeof(v2), "%s · %d/%d", srcName,
                      (src == 3) ? act : (act > 0 ? 1 : 0), (src == 3) ? maxV : 1);
        std::snprintf(s2, sizeof(s2), "Factor %.3fx · Glide %d ms",
                      haveUi_ ? ui_.effectiveFactor : 1.0f,
                      static_cast<int>(values[PL_PARAM_GLIDE_MS] + 0.5f));
    }

    {
        const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
        const char* name = choiceLabel(PL_PARAM_ENGINE_MOTOR);
        std::snprintf(v3, sizeof(v3), "%s", name);
        if (motor == 4)
        {
            const int f = static_cast<int>(values[PL_PARAM_FFT_SIZE] + 0.5f);
            const int n = 1024 << (f < 0 ? 0 : (f > 3 ? 3 : f));
            std::snprintf(s3, sizeof(s3), "N=%d · Split %.0f Hz", n,
                          values[PL_PARAM_MULTIRES_SPLIT_HZ]);
        }
        else if (motor == 2)
            std::snprintf(s3, sizeof(s3), "Window %.0f ms",
                          values[PL_PARAM_PSYNC_WINDOW_MS]);
        else if (motor == 0)
        {
            const int f = static_cast<int>(values[PL_PARAM_FFT_SIZE] + 0.5f);
            std::snprintf(s3, sizeof(s3), "N=%d · OS %dx", 1024 << (f < 0 ? 0 : (f > 3 ? 3 : f)),
                          (values[PL_PARAM_OVERSAMPLING] > 0.5f) ? 8 : 4);
        }
        else
            std::snprintf(s3, sizeof(s3), "Time-domain");
    }

    {
        const int fm = static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
        const char* mode = choiceLabel(PL_PARAM_FORMANT_MODE);
        std::snprintf(v4, sizeof(v4), "%s", mode);
        if (fm == 0)
            std::snprintf(s4, sizeof(s4), "Bypassed");
        else
        {
            const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
            const char* model = (motor == 0) ? "Cepstrum"
                                             : choiceLabel(PL_PARAM_FORMANT_MODEL);
            std::snprintf(s4, sizeof(s4), "Lock %d%% · Depth %d%% · %s",
                          static_cast<int>(values[PL_PARAM_FORMANT_SHIFT] + 0.5f),
                          static_cast<int>(values[PL_PARAM_FORMANT_MIX] + 0.5f), model);
        }
    }

    {
        const double wet = values[PL_PARAM_DRY_WET];
        std::snprintf(v5, sizeof(v5), "%.1f%% Wet", wet);
        std::snprintf(s5, sizeof(s5), "%s · Spread %.0f%%",
                      choiceLabel(PL_PARAM_VOICE_MIX), values[PL_PARAM_SPREAD]);
    }

    const char* vals[6] = { v0, v1, v2, v3, v4, v5 };
    const char* subs[6] = { s0, s1, s2, s3, s4, s5 };

    for (int i = 0; i < 6; ++i)
    {
        const ImVec2 pmin(innerX + static_cast<float>(i) * (cardW + gap),
                          pos.y + 6.0f);
        const ImVec2 pmax(pmin.x + cardW, pmin.y + cardH);
        const bool active = (chainActive_ == i);
        dl->AddRectFilled(pmin, pmax, active ? t.bgElevated : t.bgPanel, 3.0f);
        dl->AddRect(pmin, pmax, active ? colors[i] : t.border, 3.0f, 0, 1.0f);
        if (active)
            dl->AddRectFilled(ImVec2(pmin.x, pmin.y), ImVec2(pmax.x, pmin.y + 2.0f),
                              colors[i]);

        const bool hasToggle = (i == 1 || i == 4);
        const ImVec2 togSize(42.0f, 18.0f);
        const ImVec2 togMin(pmax.x - 10.0f - togSize.x, pmin.y + 8.0f);

        /* Uniform inner padding; the right inset keeps text clear of the
         * border and, for cards 1/4, of the toggle badge. */
        const float clipRight = hasToggle ? (togMin.x - 6.0f) : (pmax.x - 10.0f);
        dl->PushClipRect(ImVec2(pmin.x + 2.0f, pmin.y + 2.0f),
                         ImVec2(clipRight, pmax.y - 4.0f), true);
        led(dl, ImVec2(pmin.x + 13.0f, pmin.y + 14.0f), 2.8f, colors[i], true);
        text(dl, ImVec2(pmin.x + 21.0f, pmin.y + 8.0f), t.textSecond,
             compactChain ? titlesShort[i] : titles[i], 10.0f);

        text(dl, ImVec2(pmin.x + 10.0f, pmin.y + 27.0f), colors[i], vals[i],
             11.0f, monoFont());
        if (!compactChain)
            text(dl, ImVec2(pmin.x + 10.0f, pmin.y + 46.0f), t.textMuted, subs[i],
                 9.0f, monoFont());
        dl->PopClipRect();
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

        bool toggleClicked = false;
        if (i == 1)
        {
            const bool on = values[PL_PARAM_BEATBOX_BYPASS] > 0.5f;
            toggleClicked = segButton(dl, "##bbTog", togMin, togSize,
                on ? "ON" : "OFF", on, theme().amber);
            if (toggleClicked)
                setParamValue(PL_PARAM_BEATBOX_BYPASS, on ? 0.0f : 1.0f);
        }
        else if (i == 4)
        {
            const bool on = values[PL_PARAM_FORMANT_MODE] > 0.5f;
            toggleClicked = segButton(dl, "##fmTog", togMin, togSize,
                on ? "ON" : "OFF", on, theme().violet);
            if (toggleClicked)
                setParamValue(PL_PARAM_FORMANT_MODE, on ? 0.0f : 1.0f);
        }
        ImGui::PopID();

        if (cardClicked && !toggleClicked)
        {
            deckTab_ = targets[i];
            chainActive_ = i;
            deckCollapsed_ = false;
        }
    }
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
    const float avail = size.x - 2.0f * kPadX - 5.0f * (2.0f * kSepPad);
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

    auto labelWithHelp = [&](const char* label, const char* id, const char* tip) {
        text(dl, ImVec2(x, y), t.textSecond, label, labelSize);
        const float lw = textWidth(label, labelSize);
        helpDot(id, ImVec2(x + lw + 4.0f, y - 1.0f), tip);
    };

    /* Pitch Source: four equal cells filling the column. */
    {
        const float w = avail * 0.20f;
        labelWithHelp("PITCH MODE", "qbHelpSource",
                      "Free = fixed offset, Sidechain = input 2 reference, "
                      "Mono/Poly = MIDI notes.");
        int cur = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        if (cur < 0) cur = 0;
        if (cur > 3) cur = 3;
        static const char* const qbSources[4] =
            { "Free", "Sidechain", "Mono", "Poly" };
        static const char* const qbSourcesShort[4] =
            { "Free", "Side", "Mono", "Poly" };
        if (segmented("qbSource", ImVec2(x, ctrlY), ImVec2(w, ctrlH),
                      narrow ? qbSourcesShort : qbSources, 4, &cur, t.cyan))
            setParamValue(PL_PARAM_PITCH_SOURCE, static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Pitch / Offset knob with readout beside it. */
    {
        const float w = avail * 0.15f;
        const int src = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        labelWithHelp((src == 0) ? "PITCH" : "OFFSET", "qbHelpPitch",
                      "Semitone offset. Double-click resets to 0.");
        float v = values[PL_PARAM_PITCH_SEMITONES];
        char val[24];
        std::snprintf(val, sizeof(val), narrow ? "%+.2f" : "%+.2f st", v);
        const float r = clampf(w * 0.16f, 15.0f, 18.0f);
        const float cy = ctrlY + ctrlH * 0.5f;
        bool began = false, ended = false;
        const bool kc = knob("qbPitch", ImVec2(x + r + 2.0f, cy), r, &v,
                             -24.0f, 24.0f, 0.01f, 0.0f, true, t.cyan,
                             nullptr, nullptr, true, &began, &ended);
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

    /* Engine motor. */
    {
        const float w = avail * 0.16f;
        labelWithHelp(narrow ? "ENGINE" : "PITCH ENGINE", "qbHelpEngine",
                      "Pitch engine; switching crossfades over 15 ms.");
        const PL_ParamDesc* d = pl_params_at(PL_PARAM_ENGINE_MOTOR);
        int cur = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
        ImGui::SetCursorScreenPos(ImVec2(x, ctrlY));
        ImGui::SetNextItemWidth(w);
        if (d != nullptr && ImGui::Combo("##qbEngine", &cur, d->choices,
                                         d->nChoices))
            setParamValue(PL_PARAM_ENGINE_MOTOR, static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Formant: three equal cells filling the column. */
    {
        const float w = avail * 0.18f;
        labelWithHelp("FORMANT", "qbHelpFormant",
                      "Formant mode: Off, Preserve or Flatten.");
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
            setParamValue(PL_PARAM_FORMANT_MODE, static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Beatbox bypass. */
    {
        const float w = avail * 0.16f;
        labelWithHelp(narrow ? "BEATBOX" : "BEATBOX BYPASS", "qbHelpBeatbox",
                      "Separates percussive content before the pitch shifter.");
        const PL_ParamDesc* d = pl_params_at(PL_PARAM_BEATBOX_BYPASS);
        int cur = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
        ImGui::SetCursorScreenPos(ImVec2(x, ctrlY));
        ImGui::SetNextItemWidth(w);
        if (d != nullptr && ImGui::Combo("##qbBeatbox", &cur, d->choices,
                                         d->nChoices))
            setParamValue(PL_PARAM_BEATBOX_BYPASS, static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Dry/Wet knob with readout beside it. */
    {
        const float w = avail * 0.15f;
        labelWithHelp("DRY/WET", "qbHelpDryWet",
                      "0 % = dry only, 100 % = wet only.");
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
        "Engine", "Formant & Beatbox", "Voices & Mix",
        "MIDI & Expr", "Detection"
    };
    static const char* const tabsShort[DeckCount] = {
        "Engine", "Formant", "Voices", "MIDI", "Detection"
    };
    const bool narrow = size.x < 980.0f;

    float x = pos.x + kBandPadX;
    const float ty = pos.y + 8.0f;
    ImGui::PushID("deckTabs");
    for (int i = 0; i < DeckCount; ++i)
    {
        const char* const label = narrow ? tabsShort[i] : tabs[i];
        const float w = textWidth(label, 11.0f) + 18.0f;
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
        const char* const matrixLabel = narrow ? "Params (35)"
                                               : "   Parameter Matrix (35)";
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
            matrixOpen_ = true;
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
    drawDeckTabContent(content, csize);
}

float PitchLabDpfUI::cardContentWidth() const
{
    /* Identical 14 px inner margins on both sides of every deck card; also
     * respects a scrollbar when the window is shrunk. */
    return std::max(120.0f, ImGui::GetContentRegionAvail().x);
}

void PitchLabDpfUI::drawDeckTabContent(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;

    if (deckTab_ == DeckEngine)
    {
        const float w1 = size.x * 0.36f;
        const float w2 = size.x - w1 - gap;
        const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);

        char latBadge[64];
        const double sr = vizSampleRate();
        const uint32_t lat = (plugin != nullptr) ? plugin->uiReportedLatency() : 0u;
        std::snprintf(latBadge, sizeof(latBadge), "%.1f ms (%u smp)",
                      (sr > 0.0) ? 1000.0 * static_cast<double>(lat) / sr : 0.0, lat);

        if (beginCard("##engL", pos, ImVec2(w1, size.y), "Pitch Engine",
                      t.cyan, latBadge, t.cyan))
        {
            const float cw = cardContentWidth();
            drawMotorCombo(cw);

            const char* desc = "Selects the pitch algorithm of the active voices.";
            switch (motor)
            {
            case 0: desc = "Phase Vocoder: STFT with cepstral formants. "
                           "Very clean, more latency with a larger FFT."; break;
            case 1: desc = "PSOLA: time domain, operates on periods. "
                           "Short latency, well suited for vocals."; break;
            case 2: desc = "Pitch-Sync FFT: window-synchronous to the fundamental. "
                           "The window length sets the latency."; break;
            case 3: desc = "WSOLA: waveform similarity in the time domain. "
                           "Robust, fixed short latency."; break;
            default: desc = "Multi-Res FFT: long low band plus short "
                            "high band with a live draggable split frequency."; break;
            }
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
            ImGui::TextColored(toVec4(t.textSecond), "%s", desc);
            ImGui::PopTextWrapPos();

            ImGui::Spacing();
            char lobeTxt[64];
            if (motor == 0 || motor == 4)
            {
                const int fftChoice = static_cast<int>(values[PL_PARAM_FFT_SIZE] + 0.5f);
                const int nfft = 1024 << (fftChoice < 0 ? 0 : (fftChoice > 3 ? 3 : fftChoice));
                int nActive = nfft;
                if (motor == 4)
                {
                    const int sc = static_cast<int>(values[PL_PARAM_MULTIRES_SHORT_FFT] + 0.5f);
                    nActive = (sc == 0) ? ((sr > 50000.0) ? 2048 : 1024) : (512 << (sc - 1));
                }
                const float lobe = 4.0f * static_cast<float>(sr)
                                 / static_cast<float>(std::max(64, nActive));
                std::snprintf(lobeTxt, sizeof(lobeTxt), "Main-Lobe %.0f Hz", lobe);
            }
            else if (motor == 2)
                std::snprintf(lobeTxt, sizeof(lobeTxt), "Window %.0f ms",
                              values[PL_PARAM_PSYNC_WINDOW_MS]);
            else
                std::snprintf(lobeTxt, sizeof(lobeTxt), "Time-domain");
            ImGui::TextColored(toVec4(t.textMuted), "%s", lobeTxt);
            ImGui::TextColored(toVec4(t.textMuted),
                               "Crossfade swap: 15 ms click-free");
        }
        endCard();

        const char* motorName = choiceLabel(PL_PARAM_ENGINE_MOTOR);
        char paramTitle[96];
        std::snprintf(paramTitle, sizeof(paramTitle), "%s Parameters", motorName);
        if (beginCard("##engR", ImVec2(pos.x + w1 + gap, pos.y),
                      ImVec2(w2, size.y), "Context Slot", t.cyan, paramTitle, t.cyan))
        {
            const float cw = cardContentWidth();
            if (motor == 0 || motor == 4)
            {
                drawLabeledSegmented("FFT Size", PL_PARAM_FFT_SIZE, t.cyan, cw);
                drawLabeledSegmented("Oversampling", PL_PARAM_OVERSAMPLING, t.cyan, cw);

                {
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                    const float labelW = clampf(cw * 0.48f, 150.0f, 230.0f);
                    const float controlX = rowPos.x + labelW + 8.0f;
                    const float controlW = std::max(60.0f, cw - labelW - 8.0f);
                    const char* phaseLabel = "Phase-Lock";
                    const float lr = 10.8f;
                    text(dl, ImVec2(rowPos.x, rowPos.y + 7.0f), t.textSecond,
                         phaseLabel, lr);
                    const float tw = textWidth(phaseLabel, lr);
                    helpDot("##phaseHelp", ImVec2(rowPos.x + tw + 4.0f,
                                                  rowPos.y + 4.0f),
                            "Phase-lock of the STFT synthesis (not a host "
                            "parameter, the A/B null stays untouched).");
                    badge(dl, ImVec2(rowPos.x + tw + 26.0f, rowPos.y + 6.0f),
                          "UI", t.textSecond, t.bgElevated, t.border, 16.0f);
                    const char* items[3] = { "Off", "Phase-Lock", "Region" };
                    int cur = (plugin != nullptr) ? plugin->uiPhaseLock() : 1;
                    if (segmented("##phase", ImVec2(controlX, rowPos.y),
                                  ImVec2(controlW, 26.0f), items, 3,
                                  &cur, t.cyan))
                    {
                        if (plugin != nullptr) plugin->uiSetPhaseLock(cur);
                    }
                    ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 31.0f));
                }

                if (motor == 4)
                {
                    drawLabeledSegmented("Multi-Res Short FFT",
                                         PL_PARAM_MULTIRES_SHORT_FFT, t.cyan, cw);
                    if (ImGui::Button("Auto##mr", ImVec2(70.0f, 26.0f)))
                    {
                        setParamValue(PL_PARAM_FFT_SIZE, 2.0f);
                        setParamValue(PL_PARAM_MULTIRES_SHORT_FFT, 0.0f);
                        setParamValue(PL_PARAM_MULTIRES_SPLIT_HZ, 1400.0f);
                    }
                    drawLabeledSlider("Multi-Res Split", PL_PARAM_MULTIRES_SPLIT_HZ,
                                      t.cyan, cw, "%.0f Hz");
                }
            }
            else if (motor == 2)
            {
                drawLabeledSlider("Pitch-Sync Window", PL_PARAM_PSYNC_WINDOW_MS,
                                  t.cyan, cw, "%.0f ms");
                ImGui::Spacing();
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
                ImGui::TextColored(toVec4(t.textSecond),
                    "The fixed latency follows directly from the window length "
                    "(default 40 ms ~ 65.4 ms @ 48 kHz). There is no "
                    "STFT bin overlap.");
                ImGui::PopTextWrapPos();
            }
            else
            {
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
                ImGui::TextColored(toVec4(t.textSecond),
                    "Time-domain engine: works directly on periods or waveform "
                    "segments and needs no FFT parameters.");
                ImGui::PopTextWrapPos();
                ImGui::Spacing();
                char period[48];
                const double f0 = haveUi_ ? ui_.f0 : 0.0;
                std::snprintf(period, sizeof(period), "Current period: %.1f ms",
                              (f0 > 1.0) ? (1000.0 / f0) : 0.0);
                ImGui::TextColored(toVec4(t.emerald), "%s", period);
                ImGui::TextColored(toVec4(t.textMuted),
                    haveUi_ && ui_.voiced ? "Transient Bypass: ready"
                                          : "Transient Bypass: waiting for tonal input");
            }
        }
        endCard();
        return;
    }

    const float w1 = (size.x - gap) * 0.5f;
    const float w2 = size.x - w1 - gap;
    const ImVec2 p2(pos.x + w1 + gap, pos.y);

    if (deckTab_ == DeckFormant)
    {
        if (beginCard("##fmA", pos, ImVec2(w1, size.y), "Formant Stage", t.violet,
                      "Shared LPC / NN", t.violet))
        {
            const float cw = cardContentWidth();
            drawLabeledSegmented("Formant Mode", PL_PARAM_FORMANT_MODE, t.violet, cw);
            drawLabeledCombo("Formant Model", PL_PARAM_FORMANT_MODEL, t.violet, cw);
            drawLabeledSlider("Formant Shift", PL_PARAM_FORMANT_SHIFT, t.violet,
                              cw, "%.0f %%");
            drawLabeledSlider("Formant Amount", PL_PARAM_FORMANT_MIX, t.violet,
                              cw, "%.0f %%");
            drawLabeledSlider("LPC Order", PL_PARAM_LPC_ORDER, t.violet, cw);
        }
        endCard();

        const int bb = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
        char bbadge[32];
        const double addMs = (bb > 0) ? (1000.0
            * pl_beatbox_sep_nominal_latency(vizSampleRate()) / vizSampleRate()) : 0.0;
        std::snprintf(bbadge, sizeof(bbadge), "%.1f ms", addMs);
        if (beginCard("##bbA", p2, ImVec2(w2, size.y),
                      "Pre-Stage: Beatbox / Stem Separation", t.amber,
                      bbadge, t.amber))
        {
            const float cw = cardContentWidth();
            drawLabeledCombo("Beatbox Bypass", PL_PARAM_BEATBOX_BYPASS, t.amber, cw);
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
            ImGui::TextColored(toVec4(t.textSecond),
                "Splits kicks, snares and hi-hats off before LPC and pitch "
                "engine and mixes them back post-mix time-aligned at +0 dB.\n\n"
                "Off: 0 ms extra latency, 0 %% CPU (classic transient bypass "
                "active).\nDSP / NN: +21.3 ms @ 48 kHz; DSP <-> NN switches "
                "live without a swap.");
            ImGui::PopTextWrapPos();
        }
        endCard();
        return;
    }

    if (deckTab_ == DeckVoices)
    {
        if (beginCard("##vmA", pos, ImVec2(w1, size.y), "Pitch Control & Glide",
                      t.emerald, nullptr, t.emerald))
        {
            const float cw = cardContentWidth();
            drawParamControl(PL_PARAM_PITCH_SOURCE, t.emerald, cw);

            /* MIDI Tracking as a segmented bar. Short cell labels keep the
             * three-way choice readable when the card gets narrow. */
            const float refCtrlW = std::max(60.0f,
                cw - clampf(cw * 0.48f, 150.0f, 230.0f) - 8.0f);
            if (refCtrlW < 210.0f)
            {
                static const char* const shortRef[3] =
                    { "Target", "Relative", "Root" };
                drawLabeledSegmented("MIDI Tracking", PL_PARAM_PITCH_REFERENCE,
                                     t.emerald, cw, shortRef, 3);
            }
            else
            {
                drawLabeledSegmented("MIDI Tracking", PL_PARAM_PITCH_REFERENCE,
                                     t.emerald, cw);
            }

            drawLabeledSlider("Root Note", PL_PARAM_FIXED_REFERENCE_NOTE,
                              t.emerald, cw, "%.0f");
            drawLabeledSlider("Pitch Offset", PL_PARAM_PITCH_SEMITONES,
                              t.cyan, cw, "%+.2f st");
            drawLabeledSlider("Glide", PL_PARAM_GLIDE_MS, t.emerald, cw, "%.0f ms");
        }
        endCard();

        if (beginCard("##vmB", p2, ImVec2(w2, size.y), "Voice Pool & Stereo Mix",
                      t.emerald, "Latency-compensated Dry", t.emerald))
        {
            const float cw = cardContentWidth();
            drawLabeledSlider("Max Voices", PL_PARAM_MAX_VOICES, t.emerald, cw);
            drawParamControl(PL_PARAM_VOICE_MIX, t.emerald, cw);
            drawLabeledSlider("Stereo Spread", PL_PARAM_SPREAD, t.emerald, cw,
                              "%.1f %%");
            drawLabeledSlider("Dry/Wet", PL_PARAM_DRY_WET, t.emerald, cw, "%.1f %%");
        }
        endCard();
        return;
    }

    if (deckTab_ == DeckMidi)
    {
        if (beginCard("##miA", pos, ImVec2(w1, size.y), "MIDI-In Expression",
                      t.cyan, "CC1 · PB · AT · Vel", t.cyan))
        {
            const float cw = cardContentWidth();
            drawLabeledSlider("Pitch Wheel Range", PL_PARAM_PITCH_WHEEL_RANGE,
                              t.cyan, cw, "%.0f st");
            drawLabeledSlider("Velocity Depth", PL_PARAM_VELOCITY_DEPTH,
                              t.cyan, cw, "%.0f %%");
            drawLabeledSlider("Mod Depth", PL_PARAM_MOD_DEPTH_CENTS, t.cyan,
                              cw, "%.0f ct");
            drawParamControl(PL_PARAM_AFTERTOUCH_MODE, t.cyan, cw);
        }
        endCard();

        if (beginCard("##miB", p2, ImVec2(w2, size.y), "MIDI-Out (Audio -> MIDI)",
                      t.emerald, nullptr, t.emerald))
        {
            const float cw = cardContentWidth();
            drawParamControl(PL_PARAM_MIDI_OUT_ENABLED, t.emerald, cw);
            drawLabeledSlider("MIDI Out Bend", PL_PARAM_BEND_RANGE, t.emerald,
                              cw, "%.0f st");
            drawLabeledSlider("Velocity Floor", PL_PARAM_VELOCITY_FLOOR,
                              t.emerald, cw, "%.1f dBFS");
            drawLabeledSlider("Velocity Ceiling", PL_PARAM_VELOCITY_CEILING,
                              t.emerald, cw, "%.1f dBFS");
        }
        endCard();
        return;
    }

    /* Detection. */
    if (beginCard("##detA", pos, ImVec2(w1, size.y),
                  "Pitch Detection (YIN)", t.cyan,
                  "0 smp audio latency", t.cyan))
    {
        const float cw = cardContentWidth();
        drawLabeledSlider("Tuning (A4)", PL_PARAM_A4, t.cyan, cw, "%.1f Hz");
        drawLabeledSlider("Pitch Min", PL_PARAM_PITCH_MIN_HZ, t.cyan, cw, "%.0f Hz");
        drawLabeledSlider("Pitch Max", PL_PARAM_PITCH_MAX_HZ, t.cyan, cw, "%.0f Hz");
    }
    endCard();

    if (beginCard("##detB", p2, ImVec2(w2, size.y), "Gating & Tracking", t.cyan,
                  "12 kHz internal", t.cyan))
    {
        const float cw = cardContentWidth();
        drawLabeledSlider("Confidence Gate", PL_PARAM_CONFIDENCE_GATE, t.cyan,
                          cw, "%.2f");
        drawLabeledSlider("YIN Threshold", PL_PARAM_PITCH_THRESHOLD, t.cyan,
                          cw, "%.3f");
        drawLabeledSlider("Tracking Smoothing", PL_PARAM_TRACKING_RESPONSIVENESS,
                          t.cyan, cw, "%.2f x");
    }
    endCard();
}

// ---------------------------------------------------------------------------
// Modals
// ---------------------------------------------------------------------------
void PitchLabDpfUI::paramValueText(int index, char* out, std::size_t n) const
{
    if (out == nullptr || n == 0)
        return;
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
    {
        std::snprintf(out, n, "-");
        return;
    }
    if (d->type == PL_PARAM_CHOICE)
        std::snprintf(out, n, "%s", choiceLabel(index));
    else if (d->type == PL_PARAM_BOOL)
        std::snprintf(out, n, "%s", values[index] > 0.5f ? "On" : "Off");
    else if (d->type == PL_PARAM_INT)
    {
        const int v = static_cast<int>(std::lround(values[index]));
        if (index == PL_PARAM_FIXED_REFERENCE_NOTE)
        {
            char nm[8];
            noteName(v, nm, sizeof(nm));
            std::snprintf(out, n, "%s (%d)", nm, v);
        }
        else
            std::snprintf(out, n, "%d", v);
    }
    else if (d->unit != nullptr && d->unit[0] != '\0')
        std::snprintf(out, n, "%.2f %s", values[index], d->unit);
    else
        std::snprintf(out, n, "%.2f", values[index]);
}

const char* PitchLabDpfUI::paramContextHint(int index) const
{
    switch (index)
    {
    case PL_PARAM_FFT_SIZE:
    case PL_PARAM_OVERSAMPLING:
        return "Only with Phase Vocoder / Multi-Res FFT";
    case PL_PARAM_PSYNC_WINDOW_MS:
        return "Only with Pitch-Sync FFT";
    case PL_PARAM_MULTIRES_SHORT_FFT:
    case PL_PARAM_MULTIRES_SPLIT_HZ:
        return "Only with Multi-Res FFT";
    case PL_PARAM_FORMANT_MODEL:
        return "Only when Formant = Preserve (non-vocoder)";
    case PL_PARAM_FORMANT_SHIFT:
    case PL_PARAM_FORMANT_MIX:
    case PL_PARAM_LPC_ORDER:
        return "Only when Formant != Off";
    case PL_PARAM_PITCH_REFERENCE:
        return "Only in MIDI Mono / MIDI Poly";
    case PL_PARAM_FIXED_REFERENCE_NOTE:
        return "Only when MIDI Tracking = Fixed Root";
    case PL_PARAM_MAX_VOICES:
    case PL_PARAM_SPREAD:
        return "Only in MIDI Poly";
    case PL_PARAM_VELOCITY_DEPTH:
        return "Only in MIDI Mono / MIDI Poly";
    case PL_PARAM_BEND_RANGE:
    case PL_PARAM_VELOCITY_FLOOR:
    case PL_PARAM_VELOCITY_CEILING:
        return "Only when MIDI Out = On";
    default:
        return "Always active";
    }
}

void PitchLabDpfUI::drawHelpModal()
{
    const Theme& t = theme();
    if (helpOpen_ && !ImGui::IsPopupOpen("Help##helpModal"))
        ImGui::OpenPopup("Help##helpModal");

    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float mw = std::min(600.0f, disp.x - 40.0f);
    const float mh = std::min(460.0f, disp.y - 40.0f);
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Appearing);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, toVec4(t.bgPanel));
    ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.borderStrong));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
    if (ImGui::BeginPopupModal("Help##helpModal", nullptr,
                               ImGuiWindowFlags_NoResize))
    {
        ImGui::TextColored(toVec4(t.cyan), "Help: %s", tabName(helpTab_));
        ImGui::TextColored(toVec4(t.textSecond), "%s", tabHelpSummary(helpTab_));
        ImGui::Separator();
        ImGui::BeginChild("##helpBody", ImVec2(0.0f, mh - 155.0f), false);

        static const int kEngineIds[] = {
            PL_PARAM_ENGINE_MOTOR, PL_PARAM_FFT_SIZE, PL_PARAM_OVERSAMPLING,
            PL_PARAM_PSYNC_WINDOW_MS, PL_PARAM_MULTIRES_SHORT_FFT,
            PL_PARAM_MULTIRES_SPLIT_HZ
        };
        static const int kFormantIds[] = {
            PL_PARAM_FORMANT_MODE, PL_PARAM_FORMANT_MODEL, PL_PARAM_FORMANT_SHIFT,
            PL_PARAM_FORMANT_MIX, PL_PARAM_LPC_ORDER, PL_PARAM_BEATBOX_BYPASS
        };
        static const int kVoicesIds[] = {
            PL_PARAM_PITCH_SOURCE, PL_PARAM_PITCH_REFERENCE,
            PL_PARAM_FIXED_REFERENCE_NOTE, PL_PARAM_PITCH_SEMITONES,
            PL_PARAM_GLIDE_MS, PL_PARAM_MAX_VOICES, PL_PARAM_VOICE_MIX,
            PL_PARAM_SPREAD, PL_PARAM_DRY_WET
        };
        static const int kMidiIds[] = {
            PL_PARAM_PITCH_WHEEL_RANGE, PL_PARAM_VELOCITY_DEPTH,
            PL_PARAM_MOD_DEPTH_CENTS, PL_PARAM_AFTERTOUCH_MODE,
            PL_PARAM_MIDI_OUT_ENABLED, PL_PARAM_BEND_RANGE,
            PL_PARAM_VELOCITY_FLOOR, PL_PARAM_VELOCITY_CEILING
        };
        static const int kDetectIds[] = {
            PL_PARAM_A4, PL_PARAM_PITCH_MIN_HZ, PL_PARAM_PITCH_MAX_HZ,
            PL_PARAM_CONFIDENCE_GATE, PL_PARAM_PITCH_THRESHOLD,
            PL_PARAM_TRACKING_RESPONSIVENESS
        };

        const int* ids = kEngineIds;
        int count = static_cast<int>(sizeof(kEngineIds) / sizeof(kEngineIds[0]));
        if (helpTab_ == DeckFormant)
        {
            ids = kFormantIds;
            count = static_cast<int>(sizeof(kFormantIds) / sizeof(kFormantIds[0]));
        }
        else if (helpTab_ == DeckVoices)
        {
            ids = kVoicesIds;
            count = static_cast<int>(sizeof(kVoicesIds) / sizeof(kVoicesIds[0]));
        }
        else if (helpTab_ == DeckMidi)
        {
            ids = kMidiIds;
            count = static_cast<int>(sizeof(kMidiIds) / sizeof(kMidiIds[0]));
        }
        else if (helpTab_ == DeckDetection)
        {
            ids = kDetectIds;
            count = static_cast<int>(sizeof(kDetectIds) / sizeof(kDetectIds[0]));
        }

        auto drawHelpCard = [&](int idx) {
            const PL_ParamDesc* d = pl_params_at(idx);
            if (d == nullptr)
                return;
            char val[64];
            paramValueText(idx, val, sizeof(val));

            ImGui::PushID(idx);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgPanel));
            ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));
            const bool cardOpen = ImGui::BeginChild(
                "##helpCard", ImVec2(0.0f, 0.0f),
                ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            if (cardOpen)
            {
                ImGui::TextColored(toVec4(t.cyan), "%s", d->label);
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::TextColored(toVec4(t.textMuted), "%s", d->id);

                const float right = ImGui::GetCursorPosX()
                                  + ImGui::GetContentRegionAvail().x;
                const float bw = textWidth(val, 10.5f, monoFont()) + 10.0f;
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f,
                                         right - bw));
                ImDrawList* cdl = ImGui::GetWindowDrawList();
                badge(cdl, ImGui::GetCursorScreenPos(), val, t.text, t.bgElevated,
                      t.border, 18.0f);
                ImGui::Dummy(ImVec2(bw, 18.0f));

                ImGui::PushTextWrapPos(right);
                ImGui::TextColored(toVec4(t.textSecond), "%s",
                                   (d->doc != nullptr) ? d->doc : "");
                ImGui::PopTextWrapPos();
                ImGui::Spacing();
                ImGui::TextColored(toVec4(t.textMuted), "%s",
                                   paramContextHint(idx));

                const char* autoTxt = d->automatable ? "Live Auto" : "Live Ctrl";
                const float aw = ImGui::CalcTextSize(autoTxt).x;
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f,
                                         right - aw));
                ImGui::TextColored(toVec4(d->automatable ? t.amber : t.cyan),
                                   "%s", autoTxt);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
            ImGui::PopID();
            ImGui::Spacing();
        };

        for (int i = 0; i < count; ++i)
            drawHelpCard(ids[i]);

        if (helpTab_ == DeckEngine)
        {
            const char* val = "?";
            if (plugin != nullptr)
            {
                const int m = plugin->uiPhaseLock();
                val = (m == 0) ? "Off" : (m == 1 ? "Phase-Lock" : "Region");
            }
            ImGui::PushID("phaseHelpCard");
            ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgPanel));
            ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));
            const bool phaseCardOpen = ImGui::BeginChild(
                "##helpPhase", ImVec2(0.0f, 0.0f),
                ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            if (phaseCardOpen)
            {
                ImGui::TextColored(toVec4(t.cyan), "Phase-Lock");
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::TextColored(toVec4(t.textMuted), "UI");
                const float right = ImGui::GetCursorPosX()
                                  + ImGui::GetContentRegionAvail().x;
                const float bw = textWidth(val, 10.5f, monoFont()) + 10.0f;
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f,
                                         right - bw));
                ImDrawList* cdl = ImGui::GetWindowDrawList();
                badge(cdl, ImGui::GetCursorScreenPos(), val, t.text, t.bgElevated,
                      t.border, 18.0f);
                ImGui::Dummy(ImVec2(bw, 18.0f));
                ImGui::PushTextWrapPos(right);
                ImGui::TextColored(toVec4(t.textSecond),
                    "Identity phase-locking of the STFT synthesis. Not a host "
                    "parameter, so the A/B null comparison stays untouched.");
                ImGui::PopTextWrapPos();
                ImGui::Spacing();
                ImGui::TextColored(toVec4(t.textMuted), "Always active");
                const float aw = ImGui::CalcTextSize("Live Ctrl").x;
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f,
                                         right - aw));
                ImGui::TextColored(toVec4(t.cyan), "Live Ctrl");
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
            ImGui::PopID();
        }

        ImGui::EndChild();
        ImGui::Spacing();
        if (ImGui::Button("Close", ImVec2(140.0f, 28.0f)))
        {
            helpOpen_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

void PitchLabDpfUI::drawMatrixModal()
{
    const Theme& t = theme();
    if (matrixOpen_ && !ImGui::IsPopupOpen("Parameter Matrix##matrixModal"))
        ImGui::OpenPopup("Parameter Matrix##matrixModal");

    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float mw = std::min(880.0f, disp.x - 40.0f);
    const float mh = std::min(500.0f, disp.y - 40.0f);
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Appearing);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, toVec4(t.bgPanel));
    ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.borderStrong));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
    if (ImGui::BeginPopupModal("Parameter Matrix##matrixModal", nullptr,
                               ImGuiWindowFlags_NoResize))
    {
        ImGui::TextColored(toVec4(t.cyan),
                           "Parameter Matrix (%d Host Parameters)", PL_PARAM_COUNT);
        ImGui::SameLine();
        if (ImGui::Button("Reset All"))
        {
            for (int i = 0; i < PL_PARAM_COUNT; ++i)
            {
                const PL_ParamDesc* d = pl_params_at(i);
                if (d != nullptr)
                    setParamValue(i, static_cast<float>(d->def));
            }
        }
        ImGui::Separator();

        if (ImGui::BeginTable("##matrix", 6,
                ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                ImVec2(0.0f, std::max(180.0f, mh - 170.0f))))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 150.0f);
            ImGui::TableSetupColumn("Label", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableSetupColumn("Range", ImGuiTableColumnFlags_WidthFixed, 120.0f);
            ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 110.0f);
            ImGui::TableSetupColumn("Reset", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableHeadersRow();

            for (int i = 0; i < PL_PARAM_COUNT; ++i)
            {
                const PL_ParamDesc* d = pl_params_at(i);
                if (d == nullptr)
                    continue;
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextColored(toVec4(paramEnabled(i) ? t.textSecond
                                                          : t.textMuted),
                                   "%s", d->id);
                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(d->label);
                ImGui::TableSetColumnIndex(2);
                {
                    const char* ty = (d->type == PL_PARAM_FLOAT) ? "Float"
                                   : (d->type == PL_PARAM_INT) ? "Int"
                                   : (d->type == PL_PARAM_CHOICE) ? "Choice"
                                   : "Bool";
                    ImGui::TextColored(toVec4(t.textMuted), "%s", ty);
                }
                ImGui::TableSetColumnIndex(3);
                {
                    char rng[64];
                    if (d->type == PL_PARAM_CHOICE)
                        std::snprintf(rng, sizeof(rng), "%d choices", d->nChoices);
                    else if (d->type == PL_PARAM_BOOL)
                        std::snprintf(rng, sizeof(rng), "Off / On");
                    else
                        std::snprintf(rng, sizeof(rng), "%.1f .. %.1f", d->min, d->max);
                    ImGui::TextColored(toVec4(t.textMuted), "%s", rng);
                }
                ImGui::TableSetColumnIndex(4);
                if (d->type == PL_PARAM_CHOICE)
                    ImGui::TextColored(toVec4(t.text), "%s", choiceLabel(i));
                else if (d->type == PL_PARAM_BOOL)
                    ImGui::TextColored(toVec4(t.text), "%s",
                                       values[i] > 0.5f ? "On" : "Off");
                else
                    ImGui::TextColored(toVec4(t.text), "%.2f", values[i]);
                ImGui::TableSetColumnIndex(5);
                ImGui::PushID(i);
                if (ImGui::SmallButton("Reset"))
                    setParamValue(i, static_cast<float>(d->def));
                ImGui::PopID();
            }
            ImGui::EndTable();
        }

        ImGui::Spacing();
        if (ImGui::Button("Close", ImVec2(120.0f, 26.0f)))
        {
            matrixOpen_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

// ---------------------------------------------------------------------------
// Root frame
// ---------------------------------------------------------------------------
void PitchLabDpfUI::buildUi()
{
    ImGuiIO& io = ImGui::GetIO();

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(io.DisplaySize);

    const ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoScrollbar;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const bool open = ImGui::Begin("PitchLab##root", nullptr, flags);
    ImGui::PopStyleVar(2);

    if (!open)
    {
        ImGui::End();
        return;
    }

    if (plugin == nullptr)
        fetchPlugin();

    if (plugin != nullptr)
    {
        if (plugin->uiReportedLatency() != lastReportedLatency_)
        {
            lastReportedLatency_ = plugin->uiReportedLatency();
            flashSwap();
        }
        haveUi_ = plugin->telemetry().getUi(ui_);
    }
    else
        haveUi_ = false;

    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 win = io.DisplaySize;
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), win, t.bgOuter);

    const float pad = kOuterPad;
    const float headerH = 48.0f;
    const float chainH = 78.0f;
    const float quickH = 78.0f;
    const float gap = kSectionGap;

    float y = pad;
    const float w = win.x - 2.0f * pad;
    drawHeader(ImVec2(pad, y), ImVec2(w, headerH));
    y += headerH + gap;
    drawChain(ImVec2(pad, y), ImVec2(w, chainH));
    y += chainH + gap;

    const float bottom = win.y - pad;
    const float avail = bottom - y - quickH - 2.0f * gap;

    /* The visualization stage owns the vertical resize budget. The deck keeps
     * a comfortable preferred height; only on very short windows does it
     * shrink and become scrollable. Collapsed it keeps just its 42 px tab
     * strip, so the freed height goes straight to the stage. */
    constexpr float kDeckCollapsedH = 42.0f;
    const float deckPreferred = 262.0f;
    const float minStage = 230.0f;
    float deckH;
    float stageH;
    if (deckCollapsed_)
    {
        deckH = kDeckCollapsedH;
        stageH = std::max(minStage, avail - deckH);
    }
    else
    {
        deckH = std::min(deckPreferred, std::max(140.0f, avail - minStage));
        stageH = avail - deckH;
        if (stageH < minStage)
        {
            stageH = minStage;
            deckH = avail - stageH;
        }
    }

    viz_.draw(*this, ImVec2(pad, y), ImVec2(w, stageH), io.DeltaTime);
    y += stageH + gap;

    drawQuickBar(ImVec2(pad, y), ImVec2(w, quickH));
    y += quickH + gap;

    drawDeck(ImVec2(pad, y), ImVec2(w, deckCollapsed_
                                        ? std::max(kDeckCollapsedH, bottom - y)
                                        : std::max(100.0f, bottom - y)));

    drawHelpModal();
    drawMatrixModal();

    ImGui::End();
}

// ---------------------------------------------------------------------------
// DPF UI callbacks
// ---------------------------------------------------------------------------
void PitchLabDpfUI::onDisplay()
{
    /* The DGL window does not exist yet while the UI object is constructed;
     * register the 16 ms frame timer on the first real frame instead. */
    if (!frameTimerRegistered_)
        frameTimerRegistered_ = getWindow().addIdleCallback(&frameTimer_, 16);

#ifdef DGL_USE_OPENGL3
    const DGL_NAMESPACE::OpenGL3GraphicsContext& gl3 =
        static_cast<const DGL_NAMESPACE::OpenGL3GraphicsContext&>(getGraphicsContext());
    glUseProgram(0);
#endif

    ImGui::SetCurrentContext(context);

    if (plugin == nullptr)
        fetchPlugin();

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(getWidth()), static_cast<float>(getHeight()));

    const double tt = nowSeconds();
    double dt = tt - lastFrameTime;
    lastFrameTime = tt;
    if (dt <= 0.0 || dt > 0.25)
        dt = 1.0 / kTargetFps;
    io.DeltaTime = static_cast<float>(dt);

    repaintScheduled_ = false;

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    buildUi();

    ImGui::Render();
    if (ImDrawData* const drawData = ImGui::GetDrawData())
        ImGui_ImplOpenGL3_RenderDrawData(drawData);

#ifdef DGL_USE_OPENGL3
    glUseProgram(gl3.program);
#endif
}

void PitchLabDpfUI::uiIdle()
{
    requestThrottledRepaint();
}

void PitchLabDpfUI::requestThrottledRepaint()
{
    const double now = nowSeconds();

    if (repaintScheduled_)
    {
        /* A host may drop the expose event (e.g. window minimised); recover
         * cleanly instead of staying stuck forever. */
        if (now - lastRepaintRequest_ < 0.25)
            return;
        repaintScheduled_ = false;
    }

    /* The 16 ms window timer fires slightly before the exact 16.67 ms
     * budget; a 1 ms tolerance prevents a 30 Hz beat (every second tick). */
    if (now - lastRepaintTime_ >= kFrameIntervalSec - 0.001)
    {
        lastRepaintTime_ = now;
        lastRepaintRequest_ = now;
        repaintScheduled_ = true;
        repaint();
    }
}

void PitchLabDpfUI::applyModifiers(uint mod)
{
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Shift, (mod & DGL_NAMESPACE::kModifierShift) != 0);
    io.AddKeyEvent(ImGuiMod_Ctrl, (mod & DGL_NAMESPACE::kModifierControl) != 0);
    io.AddKeyEvent(ImGuiMod_Alt, (mod & DGL_NAMESPACE::kModifierAlt) != 0);
    io.AddKeyEvent(ImGuiMod_Super, (mod & DGL_NAMESPACE::kModifierSuper) != 0);
    lastModifiers = mod;
}

void PitchLabDpfUI::handleKey(uint key, bool press)
{
    ImGuiKey k = ImGuiKey_None;
    if (key >= 'a' && key <= 'z') k = static_cast<ImGuiKey>(ImGuiKey_A + (key - 'a'));
    else if (key >= 'A' && key <= 'Z') k = static_cast<ImGuiKey>(ImGuiKey_A + (key - 'A'));
    else if (key >= '0' && key <= '9') k = static_cast<ImGuiKey>(ImGuiKey_0 + (key - '0'));
    else
    {
        switch (key)
        {
        case DGL_NAMESPACE::kKeyBackspace: k = ImGuiKey_Backspace; break;
        case DGL_NAMESPACE::kKeyTab:       k = ImGuiKey_Tab; break;
        case DGL_NAMESPACE::kKeyEnter:     k = ImGuiKey_Enter; break;
        case DGL_NAMESPACE::kKeyEscape:    k = ImGuiKey_Escape; break;
        case DGL_NAMESPACE::kKeyDelete:    k = ImGuiKey_Delete; break;
        case DGL_NAMESPACE::kKeySpace:     k = ImGuiKey_Space; break;
        case DGL_NAMESPACE::kKeyHome:      k = ImGuiKey_Home; break;
        case DGL_NAMESPACE::kKeyEnd:       k = ImGuiKey_End; break;
        case DGL_NAMESPACE::kKeyLeft:      k = ImGuiKey_LeftArrow; break;
        case DGL_NAMESPACE::kKeyRight:     k = ImGuiKey_RightArrow; break;
        case DGL_NAMESPACE::kKeyUp:        k = ImGuiKey_UpArrow; break;
        case DGL_NAMESPACE::kKeyDown:      k = ImGuiKey_DownArrow; break;
        default: break;
        }
    }
    if (k != ImGuiKey_None)
        ImGui::GetIO().AddKeyEvent(k, press);
}

bool PitchLabDpfUI::onMouse(const MouseEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);

    int button = -1;
    if (ev.button == 1) button = 0;
    else if (ev.button == 3) button = 2;
    else if (ev.button == 2) button = 1;

    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(static_cast<float>(ev.pos.getX()),
                        static_cast<float>(ev.pos.getY()));
    if (button >= 0)
        io.AddMouseButtonEvent(button, ev.press);
    requestThrottledRepaint();
    return true;
}

bool PitchLabDpfUI::onMotion(const MotionEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(ev.pos.getX()),
                                    static_cast<float>(ev.pos.getY()));
    requestThrottledRepaint();
    return true;
}

bool PitchLabDpfUI::onScroll(const ScrollEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(static_cast<float>(ev.pos.getX()),
                        static_cast<float>(ev.pos.getY()));
    io.AddMouseWheelEvent(static_cast<float>(ev.delta.getX()),
                          static_cast<float>(ev.delta.getY()));
    requestThrottledRepaint();
    return true;
}

bool PitchLabDpfUI::onKeyboard(const KeyboardEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    applyModifiers(ev.mod);
    handleKey(ev.key, ev.press);
    requestThrottledRepaint();
    return true;
}

bool PitchLabDpfUI::onCharacterInput(const CharacterInputEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    ImGui::GetIO().AddInputCharacter(static_cast<unsigned int>(ev.character));
    requestThrottledRepaint();
    return true;
}

void PitchLabDpfUI::parameterChanged(uint32_t index, float value)
{
    if (index < static_cast<uint32_t>(PL_PARAM_COUNT))
        values[index] = value;
    requestThrottledRepaint();
}

void PitchLabDpfUI::stateChanged(const char* key, const char* value)
{
    (void)key;
    (void)value;
}

END_NAMESPACE_DISTRHO

// ---------------------------------------------------------------------------
// DPF UI entry point
// ---------------------------------------------------------------------------
START_NAMESPACE_DISTRHO

UI* createUI()
{
    return new PitchLabDpfUI();
}

END_NAMESPACE_DISTRHO
