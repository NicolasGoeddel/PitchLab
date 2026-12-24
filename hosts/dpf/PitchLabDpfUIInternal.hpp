/*
 * PitchLab - DPF Lab UI internal shared helpers.
 *
 * Private to hosts/dpf: layout constants and helpers shared by the split
 * PitchLabDpfUI*.cpp translation units. Not a public interface.
 */
#ifndef PL_DPF_UI_INTERNAL_HPP_INCLUDED
#define PL_DPF_UI_INTERNAL_HPP_INCLUDED

#include <cstddef>

namespace pldpf {

/* Portable GL program bind (implemented in DpfImguiBackend.cpp). */
void imguiGlUseProgram(unsigned int program);

/* WP-120 T3 Stage 1: read the current OpenGL viewport (x, y, w, h) without
 * pulling <GL/gl.h> into other translation units. */
void imguiGlGetViewport(int out[4]);

namespace ui_detail {

/* Unified spacing scale (window -> band -> card). */
constexpr float kOuterPad   = 10.0f;
constexpr float kSectionGap = 8.0f;
constexpr float kBandPadX   = 12.0f;
constexpr float kCardPadX   = 14.0f;
constexpr float kCardPadY   = 10.0f;
/* WP-81c: tighter deck row pitch so all five-row cards fit at 1140x800
 * without scrollbars (5 x 29 = 145 px). */
constexpr float kRowPitch   = 29.0f;
constexpr float kControlH   = 24.0f;

inline float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline int clampi(int v, int lo, int hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

/* Paket I.4: rich quick-help text for every host parameter. The summary is a
 * crisp one-liner; the detail explains in plain studio English what the
 * control actually does to the sound. */
struct RichHelpText
{
    const char* summary;
    const char* detail;
};

/* WP-99: einheitliche Beschriftung eines Fixed-Stack-Slots. */
void stackSlotLabel(int v, char* out, std::size_t n);
const char* tabName(int tab);
const char* tabHelpSummary(int tab);
RichHelpText paramHelpText(int index);
void buildParamMeta(int index, bool swap, char* out, std::size_t n);

} // namespace ui_detail
} // namespace pldpf

#endif /* PL_DPF_UI_INTERNAL_HPP_INCLUDED */
