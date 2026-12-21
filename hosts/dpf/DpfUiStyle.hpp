/*
 * PitchLab - DPF Lab UI design system (Package I, Step 2).
 *
 * Exact Dark-Lab tokens from docs/UI/pitchlab_ui_prototype_dpf_nanovg_konzept.html
 * plus small ImDrawList widgets (rotary arc knob, segmented bar, badges, LEDs).
 *
 * Pure UI code: no DSP, no allocation on the audio thread. All helpers draw
 * into the current ImGui frame and use InvisibleButton for hit-testing.
 */
#ifndef PL_DPF_UI_STYLE_HPP_INCLUDED
#define PL_DPF_UI_STYLE_HPP_INCLUDED

#include "imgui.h"

namespace pldpf {

/* ------------------------------------------------------------------ */
/*                       Design tokens                                */
/* ------------------------------------------------------------------ */
struct Theme
{
    ImU32 bgOuter;       /* #07090C */
    ImU32 bgPlugin;      /* #0C0F14 */
    ImU32 bgPanel;       /* #12171F */
    ImU32 bgElevated;    /* #181F2A */
    ImU32 bgInput;       /* #0D1117 */
    ImU32 bgChain;       /* #0E131A */
    ImU32 bgHover;       /* #1E2736 */

    ImU32 border;        /* #232C3B */
    ImU32 borderStrong;  /* #324054 */

    ImU32 cyan;          /* #22D3EE */
    ImU32 emerald;       /* #34D399 */
    ImU32 amber;         /* #F59E0B */
    ImU32 violet;        /* #D946EF */
    ImU32 rose;          /* #F43F5E */
    ImU32 blue;          /* #60A5FA */

    ImU32 text;          /* #E6EDF3 */
    ImU32 textSecond;    /* #9BA8BA */
    ImU32 textMuted;     /* #64748B */
};

const Theme& theme();

/* Color helpers. ImU32 is IM_COL32 packed (ABGR in memory). */
ImU32 ac(ImU32 color, float alpha);
ImU32 mix(ImU32 a, ImU32 b, float t);
ImVec4 toVec4(ImU32 color);

/* Apply the dark-lab ImGuiStyle and load fonts (falls back safely). */
void applyStyle();
void loadFonts();
ImFont* uiFont();
ImFont* monoFont();

/* Text helpers. `size <= 0` uses the font's native size. */
void text(ImDrawList* dl, ImVec2 pos, ImU32 col, const char* txt,
          float size = 0.0f, ImFont* font = nullptr);
void textRight(ImDrawList* dl, ImVec2 rightPos, ImU32 col, const char* txt,
               float size = 0.0f, ImFont* font = nullptr);
float textWidth(const char* txt, float size = 0.0f, ImFont* font = nullptr);

/* Panel / pill primitives. */
void panel(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 bg, ImU32 border,
           float rounding = 3.0f, float borderSize = 1.0f);
ImVec2 badge(ImDrawList* dl, ImVec2 min, const char* txt, ImU32 fg,
             ImU32 bg, ImU32 border, float height = 16.0f);
void led(ImDrawList* dl, ImVec2 center, float radius, ImU32 color, bool on,
         bool glowing = true);
void meter(ImDrawList* dl, ImVec2 min, ImVec2 max, float value01, ImU32 fill,
           ImU32 bg, bool vertical = false);

/* A single interactive segment (draws text, handles click). */
bool segButton(ImDrawList* dl, const char* id, ImVec2 pos, ImVec2 size,
               const char* label, bool active, ImU32 activeColor,
               bool enabled = true, const char* tooltip = nullptr);

/* A crisp 1-px bordered multi-option toggle bar. Returns true on change. */
bool segmented(const char* id, ImVec2 pos, ImVec2 size,
               const char* const* items, int count, int* current,
               ImU32 activeColor, bool enabled = true);

/* Rotary arc knob. Value is clamped to [min,max] and quantised to step.
 * bipolar draws the fill from the 12 o'clock centre. Returns true on change.
 * Ctrl held = fine adjustment, double click = reset to `def`.
 * WP-116: optional coarseStep (> 0) snaps to coarse steps by default and
 * switches smoothly to `step` while Shift or Ctrl is held (mid-drag re-anchor
 * prevents jumps). Default 0 keeps every other knob 100 % identical. */
bool knob(const char* id, ImVec2 center, float radius, float* value,
          float min, float max, float step, float def, bool bipolar,
          ImU32 color, const char* label, const char* valueText,
          bool enabled = true, bool* beganGesture = nullptr,
          bool* endedGesture = nullptr, float coarseStep = 0.0f);

/* Small round '?' tooltip button. Returns true if hovered. */
bool helpDot(const char* id, ImVec2 pos, const char* tooltip);

/* Paket I.4: rich formatted quick-help popover (380 px card). Shows a bold
 * accent title, a one-line summary, a divider, a beginner-friendly practical
 * explanation and a muted metadata footer. Returns true if hovered. */
bool helpDotRich(const char* id, ImVec2 pos, const char* title,
                 const char* summary, const char* detail, const char* meta,
                 ImU32 accent);

/* Format helpers. */
void noteName(int note, char* out, size_t size);
double midiToHz(double midi, double a4);
double hzToMidi(double hz, double a4);
float linearToDb(float lin);

} // namespace pldpf

#endif /* PL_DPF_UI_STYLE_HPP_INCLUDED */
