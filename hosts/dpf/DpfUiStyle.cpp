/*
 * PitchLab - DPF Lab UI design system implementation.
 */
#include "DpfUiStyle.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace pldpf {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kArcStartDeg = 135.0f;
constexpr float kArcSweepDeg = 270.0f;

/* Draw-list text sizes in the layout code are authored for a compact 1x
 * prototype. Scale them up together with the loaded UI font so small labels
 * stay readable without touching every call site. */
constexpr float kTextScale = 1.28f;

float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

void arcStroke(ImDrawList* dl, ImVec2 center, float radius, float a0,
               float a1, ImU32 col, float thickness)
{
    dl->PathArcTo(center, radius, a0, a1, 48);
    dl->PathStroke(col, 0, thickness);
}

ImFont* loadOne(const char* const* paths, int count, float size)
{
    ImGuiIO& io = ImGui::GetIO();

    /* Latin-1 plus the few UI symbols used by the Lab layout. */
    static ImVector<ImWchar> ranges;
    if (ranges.empty())
    {
        ImFontGlyphRangesBuilder builder;
        builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
        builder.AddText("≡→≈—√±·•°");
        builder.BuildRanges(&ranges);
    }

    for (int i = 0; i < count; ++i)
    {
        if (paths[i] == nullptr || paths[i][0] == '\0')
            continue;
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        cfg.OversampleV = 2;
        cfg.PixelSnapH  = false;
        ImFont* f = io.Fonts->AddFontFromFileTTF(paths[i], size, &cfg,
                                                 ranges.Data);
        if (f != nullptr)
            return f;
    }
    return nullptr;
}

} // namespace

const Theme& theme()
{
    static const Theme t = {
        IM_COL32(0x07, 0x09, 0x0C, 255), /* bgOuter */
        IM_COL32(0x0C, 0x0F, 0x14, 255), /* bgPlugin */
        IM_COL32(0x12, 0x17, 0x1F, 255), /* bgPanel */
        IM_COL32(0x18, 0x1F, 0x2A, 255), /* bgElevated */
        IM_COL32(0x0D, 0x11, 0x17, 255), /* bgInput */
        IM_COL32(0x0E, 0x13, 0x1A, 255), /* bgChain */
        IM_COL32(0x1E, 0x27, 0x36, 255), /* bgHover */
        IM_COL32(0x23, 0x2C, 0x3B, 255), /* border */
        IM_COL32(0x32, 0x40, 0x54, 255), /* borderStrong */
        IM_COL32(0x22, 0xD3, 0xEE, 255), /* cyan */
        IM_COL32(0x34, 0xD3, 0x99, 255), /* emerald */
        IM_COL32(0xF5, 0x9E, 0x0B, 255), /* amber */
        IM_COL32(0xD9, 0x46, 0xEF, 255), /* violet */
        IM_COL32(0xF4, 0x3F, 0x5E, 255), /* rose */
        IM_COL32(0x60, 0xA5, 0xFA, 255), /* blue */
        IM_COL32(0xE6, 0xED, 0xF3, 255), /* text */
        IM_COL32(0x9B, 0xA8, 0xBA, 255), /* textSecond */
        IM_COL32(0x64, 0x74, 0x8B, 255)  /* textMuted */
    };
    return t;
}

ImU32 ac(ImU32 color, float alpha)
{
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    const ImU32 a = (color >> IM_COL32_A_SHIFT) & 0xFFu;
    const ImU32 na = static_cast<ImU32>(a * alpha);
    return (color & ~IM_COL32_A_MASK) | (na << IM_COL32_A_SHIFT);
}

ImU32 mix(ImU32 a, ImU32 b, float t)
{
    t = clampf(t, 0.0f, 1.0f);
    const int ar = (a >> IM_COL32_R_SHIFT) & 0xFF, ag = (a >> IM_COL32_G_SHIFT) & 0xFF,
              ab = (a >> IM_COL32_B_SHIFT) & 0xFF, aa = (a >> IM_COL32_A_SHIFT) & 0xFF;
    const int br = (b >> IM_COL32_R_SHIFT) & 0xFF, bg = (b >> IM_COL32_G_SHIFT) & 0xFF,
              bb = (b >> IM_COL32_B_SHIFT) & 0xFF, ba = (b >> IM_COL32_A_SHIFT) & 0xFF;
    return IM_COL32(static_cast<int>(ar + (br - ar) * t),
                    static_cast<int>(ag + (bg - ag) * t),
                    static_cast<int>(ab + (bb - ab) * t),
                    static_cast<int>(aa + (ba - aa) * t));
}

ImVec4 toVec4(ImU32 color)
{
    return ImGui::ColorConvertU32ToFloat4(color);
}

void applyStyle()
{
    const Theme& t = theme();
    ImGuiStyle& s = ImGui::GetStyle();

    s.WindowRounding    = 0.0f;
    s.ChildRounding     = 3.0f;
    s.FrameRounding     = 3.0f;
    s.PopupRounding     = 4.0f;
    s.GrabRounding      = 3.0f;
    s.TabRounding       = 3.0f;
    s.ScrollbarRounding = 3.0f;
    s.WindowBorderSize  = 0.0f;
    s.ChildBorderSize   = 1.0f;
    s.FrameBorderSize   = 1.0f;
    s.WindowPadding     = ImVec2(0.0f, 0.0f);
    s.FramePadding      = ImVec2(6.0f, 3.0f);
    s.ItemSpacing       = ImVec2(6.0f, 4.0f);
    s.ItemInnerSpacing  = ImVec2(4.0f, 4.0f);
    s.ScrollbarSize     = 10.0f;
    s.DisabledAlpha     = 0.36f;

    ImVec4* c = s.Colors;
    c[ImGuiCol_Text]                  = toVec4(t.text);
    c[ImGuiCol_TextDisabled]          = toVec4(t.textMuted);
    c[ImGuiCol_WindowBg]              = toVec4(t.bgPlugin);
    c[ImGuiCol_ChildBg]               = toVec4(t.bgPanel);
    c[ImGuiCol_PopupBg]               = toVec4(t.bgElevated);
    c[ImGuiCol_Border]                = toVec4(t.border);
    c[ImGuiCol_BorderShadow]          = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg]               = toVec4(t.bgInput);
    c[ImGuiCol_FrameBgHovered]        = toVec4(t.bgHover);
    c[ImGuiCol_FrameBgActive]         = toVec4(t.bgElevated);
    c[ImGuiCol_TitleBg]               = toVec4(t.bgPanel);
    c[ImGuiCol_TitleBgActive]         = toVec4(t.bgElevated);
    c[ImGuiCol_MenuBarBg]             = toVec4(t.bgPanel);
    c[ImGuiCol_ScrollbarBg]           = toVec4(t.bgInput);
    c[ImGuiCol_ScrollbarGrab]         = toVec4(t.borderStrong);
    c[ImGuiCol_ScrollbarGrabHovered]  = toVec4(t.textMuted);
    c[ImGuiCol_ScrollbarGrabActive]   = toVec4(t.cyan);
    c[ImGuiCol_CheckMark]             = toVec4(t.cyan);
    c[ImGuiCol_SliderGrab]            = toVec4(t.cyan);
    c[ImGuiCol_SliderGrabActive]      = toVec4(t.emerald);
    c[ImGuiCol_Button]                = toVec4(t.bgElevated);
    c[ImGuiCol_ButtonHovered]         = toVec4(t.bgHover);
    c[ImGuiCol_ButtonActive]          = toVec4(t.bgPanel);
    c[ImGuiCol_Header]                = toVec4(t.bgElevated);
    c[ImGuiCol_HeaderHovered]         = toVec4(t.bgHover);
    c[ImGuiCol_HeaderActive]          = toVec4(t.bgPanel);
    c[ImGuiCol_Separator]             = toVec4(t.border);
    c[ImGuiCol_SeparatorHovered]      = toVec4(t.borderStrong);
    c[ImGuiCol_ResizeGrip]            = toVec4(t.border);
    c[ImGuiCol_Tab]                   = toVec4(t.bgPanel);
    c[ImGuiCol_TabHovered]            = toVec4(t.bgHover);
    c[ImGuiCol_TabSelected]           = toVec4(t.bgElevated);
    c[ImGuiCol_TabDimmed]             = toVec4(t.bgPanel);
    c[ImGuiCol_TabDimmedSelected]     = toVec4(t.bgElevated);
    c[ImGuiCol_PlotLines]             = toVec4(t.cyan);
    c[ImGuiCol_PlotLinesHovered]      = toVec4(t.emerald);
    c[ImGuiCol_PlotHistogram]         = toVec4(t.cyan);
    c[ImGuiCol_PlotHistogramHovered]  = toVec4(t.emerald);
    c[ImGuiCol_TableHeaderBg]         = toVec4(t.bgElevated);
    c[ImGuiCol_TableBorderStrong]     = toVec4(t.borderStrong);
    c[ImGuiCol_TableBorderLight]      = toVec4(t.border);
    c[ImGuiCol_TableRowBg]            = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt]         = toVec4(ac(t.bgPanel, 0.55f));
    c[ImGuiCol_TextSelectedBg]        = toVec4(ac(t.cyan, 0.25f));
    c[ImGuiCol_NavHighlight]          = toVec4(t.cyan);
}

void loadFonts()
{
    ImGuiIO& io = ImGui::GetIO();

    static const char* const sansPaths[] = {
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/opentype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/TTF/LiberationSans-Regular.ttf",
        /* Windows fallbacks */
        "C:/Windows/Fonts/segoeui.ttf", "C:/Windows/Fonts/arial.ttf",
        /* macOS fallbacks */
        "/System/Library/Fonts/SFNS.ttf", "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Helvetica.ttc"};
    static const char* const monoPaths[] = {
        "/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
        "/usr/share/fonts/opentype/noto/NotoSansMono-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf", "/usr/share/fonts/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
        "/usr/share/fonts/TTF/LiberationMono-Regular.ttf",
        /* Windows fallbacks */
        "C:/Windows/Fonts/consola.ttf", "C:/Windows/Fonts/cour.ttf",
        /* macOS fallbacks */
        "/System/Library/Fonts/Menlo.ttc", "/System/Library/Fonts/Supplemental/Courier New.ttf"};

    /* Fonts live in the current ImGui context's font atlas only; no process
     * globals, so two plugin instances (each with its own ImGuiContext) can
     * load and destroy their fonts independently. Slot 0 = UI sans, slot 1 =
     * mono (only when a mono TTF was actually found). */
    const int sansCount = static_cast<int>(sizeof(sansPaths) / sizeof(sansPaths[0]));
    const int monoCount = static_cast<int>(sizeof(monoPaths) / sizeof(monoPaths[0]));
    ImFont* ui = loadOne(sansPaths, sansCount, 17.0f);
    if (ui == nullptr)
        ui = io.Fonts->AddFontDefault();
    (void)loadOne(monoPaths, monoCount, 14.5f);
    io.FontDefault = ui;
}

ImFont* uiFont()
{
    ImGuiIO& io = ImGui::GetIO();
    if (io.FontDefault != nullptr)
        return io.FontDefault;
    if (!io.Fonts->Fonts.empty())
        return io.Fonts->Fonts[0];
    return ImGui::GetFont();
}

ImFont* monoFont()
{
    ImGuiIO& io = ImGui::GetIO();
    if (io.Fonts->Fonts.Size >= 2 && io.Fonts->Fonts[1] != nullptr)
        return io.Fonts->Fonts[1];
    return uiFont();
}

void text(ImDrawList* dl, ImVec2 pos, ImU32 col, const char* txt,
          float size, ImFont* font)
{
    if (dl == nullptr || txt == nullptr || txt[0] == '\0')
        return;
    ImFont* f = (font != nullptr) ? font : uiFont();
    if (f == nullptr)
        return;
    const float s = (size > 0.0f) ? (size * kTextScale) : f->FontSize;
    dl->AddText(f, s, pos, col, txt);
}

void textRight(ImDrawList* dl, ImVec2 rightPos, ImU32 col, const char* txt,
               float size, ImFont* font)
{
    const float w = textWidth(txt, size, font);
    text(dl, ImVec2(rightPos.x - w, rightPos.y), col, txt, size, font);
}

float textWidth(const char* txt, float size, ImFont* font)
{
    if (txt == nullptr || txt[0] == '\0')
        return 0.0f;
    ImFont* f = (font != nullptr) ? font : uiFont();
    if (f == nullptr)
        return 0.0f;
    const float s = (size > 0.0f) ? (size * kTextScale) : f->FontSize;
    return f->CalcTextSizeA(s, 1.0e30f, 0.0f, txt).x;
}

void panel(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 bg, ImU32 border,
           float rounding, float borderSize)
{
    dl->AddRectFilled(min, max, bg, rounding);
    if (borderSize > 0.0f)
        dl->AddRect(min, max, border, rounding, 0, borderSize);
}

ImVec2 badge(ImDrawList* dl, ImVec2 min, const char* txt, ImU32 fg,
             ImU32 bg, ImU32 border, float height)
{
    const float tw = textWidth(txt, 10.5f, monoFont());
    const ImVec2 max(min.x + tw + 10.0f, min.y + height);
    dl->AddRectFilled(min, max, bg, 2.0f);
    dl->AddRect(min, max, border, 2.0f, 0, 1.0f);
    const float fss = 10.5f * kTextScale;
    text(dl, ImVec2(min.x + 5.0f, min.y + (height - fss) * 0.5f - 0.5f),
         fg, txt, 10.5f, monoFont());
    return ImVec2(max.x - min.x, height);
}

void led(ImDrawList* dl, ImVec2 center, float radius, ImU32 color, bool on,
         bool glowing)
{
    const ImU32 c = on ? color : ac(theme().textMuted, 0.45f);
    if (on && glowing)
        dl->AddCircleFilled(center, radius * 2.4f, ac(color, 0.14f), 16);
    dl->AddCircleFilled(center, radius, c, 16);
}

void meter(ImDrawList* dl, ImVec2 min, ImVec2 max, float value01, ImU32 fill,
           ImU32 bg, bool vertical)
{
    value01 = clampf(value01, 0.0f, 1.0f);
    dl->AddRectFilled(min, max, bg, 2.0f);
    if (vertical)
    {
        const float h = (max.y - min.y) * value01;
        dl->AddRectFilled(ImVec2(min.x, max.y - h), max, fill, 2.0f);
    }
    else
    {
        const float w = (max.x - min.x) * value01;
        dl->AddRectFilled(min, ImVec2(min.x + w, max.y), fill, 2.0f);
    }
}

bool segButton(ImDrawList* dl, const char* id, ImVec2 pos, ImVec2 size,
               const char* label, bool active, ImU32 activeColor,
               bool enabled, const char* tooltip)
{
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton(id, size);

    const bool hovered = ImGui::IsItemHovered();
    bool clicked = false;
    if (hovered && enabled && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        clicked = true;

    const Theme& t = theme();
    ImU32 bg = active ? ac(activeColor, 0.18f) : IM_COL32(0, 0, 0, 0);
    if (hovered && enabled && !active)
        bg = t.bgHover;
    ImU32 border = active ? activeColor : IM_COL32(0, 0, 0, 0);
    if (enabled && !active && hovered)
        border = t.borderStrong;

    if ((bg >> IM_COL32_A_SHIFT) != 0)
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), bg, 2.0f);
    if ((border >> IM_COL32_A_SHIFT) != 0)
        dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), border, 2.0f,
                    0, 1.0f);

    float fs = (size.y < 24.0f) ? 11.0f : 12.0f;
    while (fs > 8.0f && textWidth(label, fs, uiFont()) > size.x - 6.0f)
        fs -= 0.5f;
    const float fss = fs * kTextScale;
    const float tw = textWidth(label, fs, uiFont());
    ImU32 fg = active ? activeColor : t.textSecond;
    if (!enabled)
        fg = ac(t.textMuted, 0.9f);
    text(dl, ImVec2(pos.x + (size.x - tw) * 0.5f,
                    pos.y + (size.y - fss) * 0.5f - 0.5f), fg, label, fs, uiFont());

    if (hovered && tooltip != nullptr)
        ImGui::SetTooltip("%s", tooltip);

    return clicked;
}

bool segmented(const char* id, ImVec2 pos, ImVec2 size,
               const char* const* items, int count, int* current,
               ImU32 activeColor, bool enabled)
{
    if (items == nullptr || count <= 0 || current == nullptr)
        return false;

    const Theme& t = theme();
    const float cellW = size.x / static_cast<float>(count);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgInput, 3.0f);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), t.border, 3.0f, 0, 1.0f);

    bool changed = false;
    ImGui::PushID(id);
    for (int i = 0; i < count; ++i)
    {
        ImGui::PushID(i);
        const ImVec2 cmin(pos.x + cellW * static_cast<float>(i), pos.y);
        const ImVec2 csz(cellW, size.y);
        if (segButton(dl, "##seg", cmin, csz, items[i], (*current == i),
                      activeColor, enabled))
        {
            if (*current != i)
            {
                *current = i;
                changed = true;
            }
        }
        ImGui::PopID();
        if (i + 1 < count)
            dl->AddLine(ImVec2(cmin.x + cellW, pos.y + 3.0f),
                        ImVec2(cmin.x + cellW, pos.y + size.y - 3.0f), t.border);
    }
    ImGui::PopID();
    return changed;
}

bool knob(const char* id, ImVec2 center, float radius, float* value,
          float min, float max, float step, float def, bool bipolar,
          ImU32 color, const char* label, const char* valueText,
          bool enabled, bool* beganGesture, bool* endedGesture,
          float coarseStep)
{
    if (value == nullptr)
        return false;

    const Theme& t = theme();
    const float side = radius * 2.0f + 10.0f;
    ImGui::PushID(id);
    ImGui::SetCursorScreenPos(ImVec2(center.x - side * 0.5f, center.y - side * 0.5f));
    ImGui::InvisibleButton("##knob", ImVec2(side, side));
    const bool hovered = ImGui::IsItemHovered();
    const bool active  = ImGui::IsItemActive();
    const bool activated = ImGui::IsItemActivated();
    const bool deactivated = ImGui::IsItemDeactivated();
    const ImGuiID itemId = ImGui::GetItemID();
    if (beganGesture != nullptr)
        *beganGesture = activated;
    if (endedGesture != nullptr)
        *endedGesture = deactivated;
    ImGui::PopID();

    float v = clampf(*value, min, max);
    bool changed = false;
    /* WP-116: drag accumulator for coarseStep knobs (keyed by ImGui item ID;
     * 0 = idle). Other knobs leave these untouched (bit-identical path). */
    static ImGuiID sDragId = 0;
    static float sDragRaw = 0.0f;
    static bool sWasFine = false;

    if (enabled && coarseStep > 0.0f)
    {
        ImGuiIO& io = ImGui::GetIO();
        const bool fineMod = io.KeyShift || io.KeyCtrl;
        if (activated)
        {
            sDragId = itemId;
            sDragRaw = v;
            sWasFine = fineMod;
        }
        if (active && sDragId == itemId)
        {
            if (fineMod && !sWasFine)
                sDragRaw = v;
            sWasFine = fineMod;
            const float fine = io.KeyCtrl ? 0.1f
                                          : (io.KeyShift ? 0.25f : 1.0f);
            const float scale = (max - min) * fine;
            float dv = -io.MouseDelta.y * scale / 200.0f;
            dv += io.MouseDelta.x * scale / 600.0f;
            if (dv != 0.0f)
            {
                sDragRaw = clampf(sDragRaw + dv, min, max);
                const float effStep = fineMod ? step : coarseStep;
                v = (effStep > 0.0f)
                    ? (std::round(sDragRaw / effStep) * effStep)
                    : sDragRaw;
                v = clampf(v, min, max);
                if (std::fabs(v) < 1.0e-6f)
                    v = 0.0f;
            }
        }
        if (deactivated)
            sDragId = 0;
    }
    else if (enabled && active)
    {
        ImGuiIO& io = ImGui::GetIO();
        const float fine = io.KeyCtrl ? 0.1f : (io.KeyShift ? 0.25f : 1.0f);
        const float scale = (max - min) * fine;
        float dv = -io.MouseDelta.y * scale / 200.0f;
        dv += io.MouseDelta.x * scale / 600.0f;
        if (dv != 0.0f)
        {
            v += dv;
            if (step > 0.0f)
                v = std::round(v / step) * step;
            v = clampf(v, min, max);
        }
    }
    if (enabled && hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
    {
        v = def;
        changed = true;
        if (coarseStep > 0.0f)
        {
            /* Reset the accumulator / active key so a double-click reset can
             * never be pulled back by the still-held mouse button. */
            sDragId = 0;
            sWasFine = false;
        }
    }
    if (v != *value)
        changed = true;
    *value = v;

    const ImU32 ringBg = t.border;
    const ImU32 ringFg = enabled ? color : ac(color, 0.36f);
    const float a0 = kArcStartDeg * kPi / 180.0f;
    const float a1 = a0 + kArcSweepDeg * kPi / 180.0f;
    const float t01 = (max > min) ? (v - min) / (max - min) : 0.0f;
    const float av = a0 + kArcSweepDeg * t01 * kPi / 180.0f;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(center, radius + 1.0f, t.bgInput, 40);
    dl->AddCircle(center, radius + 1.0f,
                  enabled ? (active ? color : t.borderStrong)
                          : ac(t.border, 0.7f), 40, 1.0f);
    arcStroke(dl, center, radius - 2.5f, a0, a1, ac(ringBg, 0.9f), 3.0f);

    const float centreAngle = a0 + kArcSweepDeg * 0.5f * kPi / 180.0f;
    if (bipolar && v != (min + max) * 0.5f)
    {
        if (av > centreAngle)
            arcStroke(dl, center, radius - 2.5f, centreAngle, av, ringFg, 3.0f);
        else
            arcStroke(dl, center, radius - 2.5f, av, centreAngle, ringFg, 3.0f);
        const float tickR = radius - 2.5f;
        dl->AddLine(ImVec2(center.x, center.y - tickR + 1.0f),
                    ImVec2(center.x, center.y - tickR - 2.0f),
                    ac(t.textMuted, 0.9f), 1.0f);
    }
    else if (!bipolar)
    {
        arcStroke(dl, center, radius - 2.5f, a0, av, ringFg, 3.0f);
    }

    /* Small pointer line and centre dot, matching the prototype knob. */
    {
        const float px = std::cos(av);
        const float py = std::sin(av);
        dl->AddLine(ImVec2(center.x + px * (radius * 0.30f),
                           center.y + py * (radius * 0.30f)),
                    ImVec2(center.x + px * (radius - 4.0f),
                           center.y + py * (radius - 4.0f)),
                    ringFg, 2.2f);
        dl->AddCircleFilled(center, 2.0f,
                            enabled ? ac(t.text, 0.85f) : ac(t.text, 0.3f), 8);
    }

    if (valueText != nullptr && valueText[0] != '\0')
    {
        const float fs = (radius < 20.0f) ? 10.0f : 11.0f;
        const float fss = fs * kTextScale;
        const float tw = textWidth(valueText, fs, monoFont());
        text(dl, ImVec2(center.x - tw * 0.5f, center.y - fss * 0.5f - 1.0f),
             enabled ? t.text : ac(t.text, 0.4f), valueText, fs, monoFont());
    }
    if (label != nullptr && label[0] != '\0')
    {
        const float fs = 10.0f;
        const float tw = textWidth(label, fs, uiFont());
        text(dl, ImVec2(center.x - tw * 0.5f, center.y + radius + 4.0f),
             enabled ? t.textSecond : ac(t.textSecond, 0.4f), label, fs, uiFont());
    }

    return changed;
}

bool helpDot(const char* id, ImVec2 pos, const char* tooltip)
{
    const Theme& t = theme();
    ImGui::PushID(id);
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton("##help", ImVec2(18.0f, 18.0f));
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(ImVec2(pos.x + 9.0f, pos.y + 9.0f), 8.0f,
                        hovered ? t.bgHover : t.bgElevated, 16);
    dl->AddCircle(ImVec2(pos.x + 9.0f, pos.y + 9.0f), 8.0f,
                  hovered ? t.cyan : t.borderStrong, 16, 1.0f);
    const float fss = 10.5f * kTextScale;
    const float tw = textWidth("?", 10.5f, uiFont());
    text(dl, ImVec2(pos.x + 9.0f - tw * 0.5f, pos.y + 9.0f - fss * 0.5f - 0.5f),
         hovered ? t.cyan : t.textSecond, "?", 10.5f, uiFont());

    if (hovered && tooltip != nullptr)
        ImGui::SetTooltip("%s", tooltip);
    return hovered;
}

bool helpDotRich(const char* id, ImVec2 pos, const char* title,
                 const char* summary, const char* detail, const char* meta,
                 ImU32 accent)
{
    const Theme& t = theme();
    ImGui::PushID(id);
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton("##help", ImVec2(18.0f, 18.0f));
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(ImVec2(pos.x + 9.0f, pos.y + 9.0f), 8.0f,
                        hovered ? t.bgHover : t.bgElevated, 16);
    dl->AddCircle(ImVec2(pos.x + 9.0f, pos.y + 9.0f), 8.0f,
                  hovered ? accent : t.borderStrong, 16, 1.0f);
    const float fss = 10.5f * kTextScale;
    const float tw = textWidth("?", 10.5f, uiFont());
    text(dl, ImVec2(pos.x + 9.0f - tw * 0.5f, pos.y + 9.0f - fss * 0.5f - 0.5f),
         hovered ? accent : t.textSecond, "?", 10.5f, uiFont());

    if (hovered)
    {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 5.0f);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, toVec4(t.bgElevated));
        ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.borderStrong));
        ImGui::SetNextWindowSize(ImVec2(380.0f, 0.0f), ImGuiCond_Always);
        ImGui::BeginTooltip();
        ImGui::TextColored(toVec4(accent), "%s", (title != nullptr) ? title : "");
        ImGui::PushTextWrapPos(352.0f);
        ImGui::TextColored(toVec4(t.text), "%s", (summary != nullptr) ? summary : "");
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        ImGui::TextColored(toVec4(t.textSecond), "%s",
                           (detail != nullptr) ? detail : "");
        if (meta != nullptr && meta[0] != '\0')
        {
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            ImGui::TextColored(toVec4(t.textMuted), "%s", meta);
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
    }
    return hovered;
}

void noteName(int note, char* out, size_t size)
{
    static const char* const names[12] =
        { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    if (out == nullptr || size == 0)
        return;
    if (note < 0 || note > 127)
    {
        std::snprintf(out, size, "-");
        return;
    }
    std::snprintf(out, size, "%s%d", names[note % 12], note / 12 - 1);
}

double midiToHz(double midi, double a4)
{
    if (!(a4 > 0.0))
        a4 = 440.0;
    return a4 * std::pow(2.0, (midi - 69.0) / 12.0);
}

double hzToMidi(double hz, double a4)
{
    if (!(hz > 0.0))
        return -1.0;
    if (!(a4 > 0.0))
        a4 = 440.0;
    return 69.0 + 12.0 * std::log2(hz / a4);
}

float linearToDb(float lin)
{
    const float a = std::fabs(lin);
    return 20.0f * std::log10((a < 1.0e-9f) ? 1.0e-9f : a);
}

} // namespace pldpf
