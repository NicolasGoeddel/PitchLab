/*
 * PitchLab - minimal Dear ImGui shell UI for the DPF adapter (Step 1).
 *
 * Proves the full UI stack (DPF + DGL/OpenGL3 + Dear ImGui + direct telemetry
 * + bidirectional parameters). Deliberately contains NO custom plots
 * (Pitch-Roll / Waterfall / X-Ray) - those follow in Step 2.
 */
#ifndef PL_DPF_UI_HPP_INCLUDED
#define PL_DPF_UI_HPP_INCLUDED

#include <cstdint>

#include "DistrhoUI.hpp"
#include "imgui.h"

#include "PitchLabDpfPlugin.hpp"

START_NAMESPACE_DISTRHO

class PitchLabDpfUI : public UI
{
public:
    PitchLabDpfUI();
    ~PitchLabDpfUI() override;

protected:
    /* --- drawing -------------------------------------------------------- */
    void onDisplay() override;
    void uiIdle() override;

    /* --- input ---------------------------------------------------------- */
    bool onMouse(const MouseEvent& ev) override;
    bool onMotion(const MotionEvent& ev) override;
    bool onScroll(const ScrollEvent& ev) override;
    bool onKeyboard(const KeyboardEvent& ev) override;
    bool onCharacterInput(const CharacterInputEvent& ev) override;

    /* --- host -> UI ----------------------------------------------------- */
    void parameterChanged(uint32_t index, float value) override;
    void stateChanged(const char* key, const char* value) override;

private:
    void buildUi();
    void drawStatusBar();
    void drawEngineTab();
    void drawFormantTab();
    void drawPitchMixTab();
    void drawMidiTab();
    void drawDetectionTab();

    bool drawParam(int index);
    bool drawChoiceParam(int index, const char* const* items, int count);
    bool paramEnabled(int index) const;

    void syncFromPlugin();
    void fetchPlugin();
    double nowSeconds() const;
    void applyModifiers(uint mod);
    void handleKey(uint key, bool press);

    PitchLabDpfPlugin* plugin = nullptr;
    ImGuiContext* context = nullptr;

    float values[PL_PARAM_COUNT];
    uint lastModifiers = 0;
    double lastFrameTime = 0.0;

    DISTRHO_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PitchLabDpfUI)
};

END_NAMESPACE_DISTRHO

#endif /* PL_DPF_UI_HPP_INCLUDED */
