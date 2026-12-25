/*
 * PitchLab - Minimal DPF UI starter frontend (-DPL_DPF_UI=minimal, WP-121).
 *
 * Self-contained reference frontend demonstrating zero coupling to ui_lab/
 * or viz/. Only depends on DPF, Dear ImGui, shared host helpers and the
 * pure-C11 parameter descriptor.
 */
#include "DistrhoUI.hpp"
#include "OpenGL.hpp"
#include "imgui.h"
#include "imgui_impl_opengl3.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "DpfPresets.hpp"
#include "DpfUiStyle.hpp"
#include "DpfX11ResizeHelper.hpp"
#include "PitchLabDpfPlugin.hpp"
#include "pl_buildinfo.h"
#include "pl_params.h"

namespace pldpf {
void imguiGlUseProgram(unsigned int program);
} // namespace pldpf

START_NAMESPACE_DISTRHO

namespace {

constexpr int kMinimalWidth = 640;
constexpr int kMinimalHeight = 460;
constexpr int kCoreControls[] = {
    PL_PARAM_PITCH_SOURCE, PL_PARAM_ENGINE_MOTOR, PL_PARAM_PITCH_SEMITONES,
    PL_PARAM_DRY_WET,      PL_PARAM_FORMANT_MODE,
};

double nowSeconds() noexcept
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

int clampi(int v, int lo, int hi) noexcept
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

} // namespace

class MinimalDpfUI : public UI
{
  public:
    MinimalDpfUI() : UI(kMinimalWidth, kMinimalHeight)
    {
        setGeometryConstraints(520, 380, false);

        IMGUI_CHECKVERSION();
        context_ = ImGui::CreateContext();
        ImGui::SetCurrentContext(context_);

        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.DisplaySize =
            ImVec2(static_cast<float>(kMinimalWidth), static_cast<float>(kMinimalHeight));

        pldpf::loadFonts();
        pldpf::applyStyle();
        ImGui_ImplOpenGL3_Init("#version 150");

        for (int i = 0; i < PL_PARAM_COUNT; ++i) {
            const PL_ParamDesc* const d = pl_params_at(i);
            values_[i] = (d != nullptr) ? static_cast<float>(d->def) : 0.0f;
        }

        presetMgr_.init();
        lastFrameTime_ = nowSeconds();
        fetchPlugin();
    }

    ~MinimalDpfUI() override
    {
        if (plugin_ != nullptr && freezeHeld_) {
            plugin_->uiSetFreezeHold(false);
            freezeHeld_ = false;
        }
        if (plugin_ != nullptr) plugin_->telemetry().setUiVisible(false);

        if (context_ != nullptr) {
            ImGui::SetCurrentContext(context_);
            ImGui_ImplOpenGL3_Shutdown();
            ImGui::DestroyContext(context_);
            context_ = nullptr;
        }
    }

  protected:
    void onDisplay() override
    {
#ifdef DGL_USE_OPENGL3
        const DGL_NAMESPACE::OpenGL3GraphicsContext& gl3 =
            static_cast<const DGL_NAMESPACE::OpenGL3GraphicsContext&>(getGraphicsContext());
        pldpf::imguiGlUseProgram(0u);
#endif
        ImGui::SetCurrentContext(context_);
        if (plugin_ == nullptr) fetchPlugin();

        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(static_cast<float>(getWidth()), static_cast<float>(getHeight()));

        const double tt = nowSeconds();
        double dt = tt - lastFrameTime_;
        lastFrameTime_ = tt;
        if (dt <= 0.0 || dt > 0.25) dt = 1.0 / 60.0;
        io.DeltaTime = static_cast<float>(dt);

        ImGui_ImplOpenGL3_NewFrame();
        ImGui::NewFrame();
        drawPanel(io.DisplaySize);
        ImGui::Render();

        if (ImDrawData* const drawData = ImGui::GetDrawData())
            ImGui_ImplOpenGL3_RenderDrawData(drawData);

#ifdef DGL_USE_OPENGL3
        pldpf::imguiGlUseProgram(gl3.program);
#endif
    }

    void uiIdle() override
    {
        if (plugin_ != nullptr) offlineActive_ = plugin_->telemetry().isOfflineBounce();
        if (resizeHelper_.syncEmbeddedChildToParent(getWindow().getNativeWindowHandle(), false))
            repaint();
        repaint();
    }

    void onResize(const ResizeEvent& ev) override { UI::onResize(ev); }

    bool onMouse(const MouseEvent& ev) override
    {
        if (offlineActive_ || context_ == nullptr) return offlineActive_;
        ImGui::SetCurrentContext(context_);
        applyModifiers(ev.mod);
        int btn = -1;
        if (ev.button == 1)
            btn = 0;
        else if (ev.button == 3)
            btn = 2;
        else if (ev.button == 2)
            btn = 1;
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(static_cast<float>(ev.pos.getX()), static_cast<float>(ev.pos.getY()));
        if (btn >= 0) io.AddMouseButtonEvent(btn, ev.press);
        return true;
    }

    bool onMotion(const MotionEvent& ev) override
    {
        if (offlineActive_ || context_ == nullptr) return offlineActive_;
        ImGui::SetCurrentContext(context_);
        applyModifiers(ev.mod);
        ImGui::GetIO().AddMousePosEvent(static_cast<float>(ev.pos.getX()),
                                        static_cast<float>(ev.pos.getY()));
        return true;
    }

    bool onScroll(const ScrollEvent& ev) override
    {
        if (offlineActive_ || context_ == nullptr) return offlineActive_;
        ImGui::SetCurrentContext(context_);
        applyModifiers(ev.mod);
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(static_cast<float>(ev.pos.getX()), static_cast<float>(ev.pos.getY()));
        io.AddMouseWheelEvent(static_cast<float>(ev.delta.getX()),
                              static_cast<float>(ev.delta.getY()));
        return true;
    }

    bool onKeyboard(const KeyboardEvent& ev) override
    {
        if (offlineActive_ || context_ == nullptr) return offlineActive_;
        ImGui::SetCurrentContext(context_);
        applyModifiers(ev.mod);
        forwardKey(ev.key, ev.press);
        return true;
    }

    bool onCharacterInput(const CharacterInputEvent& ev) override
    {
        if (offlineActive_ || context_ == nullptr) return offlineActive_;
        ImGui::SetCurrentContext(context_);
        ImGui::GetIO().AddInputCharacter(static_cast<unsigned int>(ev.character));
        return true;
    }

    void parameterChanged(uint32_t index, float value) override
    {
        if (index < static_cast<uint32_t>(PL_PARAM_COUNT)) values_[index] = value;
    }

    void stateChanged(const char* key, const char* value) override
    {
        if (key == nullptr) return;
        if (std::strcmp(key, "activePreset") == 0) {
            activePreset_ = pldpf::DpfPresetManager::trim(value != nullptr ? value : "");
            if (!activePreset_.empty() && presetMgr_.findByName(activePreset_) == nullptr)
                activePreset_.clear();
        }
        /* Lab-specific UI state keys are intentionally ignored. */
    }

  private:
    void fetchPlugin()
    {
        if (plugin_ != nullptr) return;
        plugin_ = static_cast<PitchLabDpfPlugin*>(getPluginInstancePointer());
        if (plugin_ == nullptr) return;

        plugin_->telemetry().setUiVisible(true);
        for (int i = 0; i < PL_PARAM_COUNT; ++i)
            values_[i] = plugin_->uiParameterValue(static_cast<uint32_t>(i));
        activePreset_ = plugin_->uiActivePreset();
    }

    void applyModifiers(uint mod)
    {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiMod_Shift, (mod & DGL_NAMESPACE::kModifierShift) != 0);
        io.AddKeyEvent(ImGuiMod_Ctrl, (mod & DGL_NAMESPACE::kModifierControl) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, (mod & DGL_NAMESPACE::kModifierAlt) != 0);
        io.AddKeyEvent(ImGuiMod_Super, (mod & DGL_NAMESPACE::kModifierSuper) != 0);
    }

    void forwardKey(uint key, bool press)
    {
        ImGuiKey k = ImGuiKey_None;
        if (key >= 'a' && key <= 'z')
            k = static_cast<ImGuiKey>(ImGuiKey_A + (key - 'a'));
        else if (key >= 'A' && key <= 'Z')
            k = static_cast<ImGuiKey>(ImGuiKey_A + (key - 'A'));
        else if (key >= '0' && key <= '9')
            k = static_cast<ImGuiKey>(ImGuiKey_0 + (key - '0'));
        else {
            switch (key) {
            case DGL_NAMESPACE::kKeyBackspace:
                k = ImGuiKey_Backspace;
                break;
            case DGL_NAMESPACE::kKeyTab:
                k = ImGuiKey_Tab;
                break;
            case DGL_NAMESPACE::kKeyEnter:
                k = ImGuiKey_Enter;
                break;
            case DGL_NAMESPACE::kKeyEscape:
                k = ImGuiKey_Escape;
                break;
            case DGL_NAMESPACE::kKeyDelete:
                k = ImGuiKey_Delete;
                break;
            case DGL_NAMESPACE::kKeySpace:
                k = ImGuiKey_Space;
                break;
            case DGL_NAMESPACE::kKeyLeft:
                k = ImGuiKey_LeftArrow;
                break;
            case DGL_NAMESPACE::kKeyRight:
                k = ImGuiKey_RightArrow;
                break;
            case DGL_NAMESPACE::kKeyUp:
                k = ImGuiKey_UpArrow;
                break;
            case DGL_NAMESPACE::kKeyDown:
                k = ImGuiKey_DownArrow;
                break;
            default:
                break;
            }
        }
        if (k != ImGuiKey_None) ImGui::GetIO().AddKeyEvent(k, press);
    }

    void commitParam(int index, float val)
    {
        values_[index] = val;
        editParameter(static_cast<uint32_t>(index), true);
        setParameterValue(static_cast<uint32_t>(index), val);
        editParameter(static_cast<uint32_t>(index), false);
    }

    void loadPreset(const pldpf::DpfPreset& preset)
    {
        for (int i = 0; i < PL_PARAM_COUNT; ++i) {
            const float v = preset.params[i];
            if (std::fabs(v - values_[i]) > 1e-6f) commitParam(i, v);
        }
        char modeStr[16];
        std::snprintf(modeStr, sizeof(modeStr), "%d", clampi(preset.phaseLockMode, 0, 2));
        setState("phaseLockMode", modeStr);
        activePreset_ = preset.name;
        setState("activePreset", activePreset_.c_str());
    }

    void drawControl(int paramIndex)
    {
        const PL_ParamDesc* const d = pl_params_at(paramIndex);
        if (d == nullptr) return;
        const char* label = (d->label != nullptr) ? d->label : d->id;
        ImGui::PushID(paramIndex);
        if (d->type == PL_PARAM_CHOICE && d->choices != nullptr && d->nChoices > 0) {
            int cur =
                clampi(static_cast<int>(std::lround(values_[paramIndex])), 0, d->nChoices - 1);
            if (ImGui::Combo(label, &cur, d->choices, d->nChoices))
                commitParam(paramIndex, static_cast<float>(cur));
        }
        else if (d->type == PL_PARAM_BOOL) {
            bool b = values_[paramIndex] >= 0.5f;
            if (ImGui::Checkbox(label, &b)) commitParam(paramIndex, b ? 1.0f : 0.0f);
        }
        else {
            float v = values_[paramIndex];
            if (ImGui::SliderFloat(label, &v, static_cast<float>(d->min),
                                   static_cast<float>(d->max), "%.2f"))
                commitParam(paramIndex, v);
        }
        ImGui::PopID();
    }

    void drawPanel(ImVec2 win)
    {
        const pldpf::Theme& t = pldpf::theme();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(win);
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                                       ImGuiWindowFlags_NoSavedSettings;
        ImGui::PushStyleColor(ImGuiCol_WindowBg, pldpf::toVec4(t.bgPlugin));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 16.0f));
        if (ImGui::Begin("PitchLabMinimal##root", nullptr, flags)) {
            ImGui::Text("PitchLab v%s", PL_BUILD_VERSION);
            ImGui::SameLine();
            ImGui::TextColored(pldpf::toVec4(t.cyan), "[Minimal UI]");
            if (offlineActive_) {
                ImGui::SameLine();
                ImGui::TextColored(pldpf::toVec4(t.amber), "  OFFLINE BOUNCE");
            }
            ImGui::Separator();

            PL_UiState ui{};
            float peakInDb = -96.0f;
            float peakOutDb = -96.0f;
            bool haveUi = false;
            if (plugin_ != nullptr) {
                haveUi = plugin_->telemetry().getUi(ui);
                peakInDb = pldpf::linearToDb(plugin_->telemetry().getPeakIn());
                peakOutDb = pldpf::linearToDb(plugin_->telemetry().getPeakOut());
            }
            char noteBuf[16] = "--";
            if (haveUi && ui.voiced && ui.note >= 0)
                pldpf::noteName(ui.note, noteBuf, sizeof(noteBuf));
            ImGui::Text("Pitch: %-4s  (%.1f Hz)   |   In: %.1f dB   Out: %.1f dB", noteBuf,
                        (haveUi && ui.voiced) ? ui.f0 : 0.0f, peakInDb, peakOutDb);
            ImGui::Spacing();

            const char* preview = activePreset_.empty() ? "(Select Preset)" : activePreset_.c_str();
            if (ImGui::BeginCombo("Preset", preview)) {
                for (const pldpf::DpfPreset& p : presetMgr_.presets()) {
                    const bool selected = (p.name == activePreset_);
                    if (ImGui::Selectable(p.name.c_str(), selected)) loadPreset(p);
                    if (selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            for (int paramIdx : kCoreControls)
                drawControl(paramIdx);
            ImGui::Spacing();

            ImGui::Button(freezeHeld_ ? "Freeze (Held)" : "Hold to Freeze", ImVec2(160.0f, 32.0f));
            const bool wantHold = ImGui::IsItemActive();
            if (plugin_ != nullptr && wantHold != freezeHeld_) {
                plugin_->uiSetFreezeHold(wantHold);
                freezeHeld_ = wantHold;
            }
        }
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }

    ImGuiContext* context_ = nullptr;
    PitchLabDpfPlugin* plugin_ = nullptr;
    pldpf::DpfPresetManager presetMgr_;
    DpfX11ResizeHelper resizeHelper_;
    std::string activePreset_;
    float values_[PL_PARAM_COUNT] = {};
    double lastFrameTime_ = 0.0;
    bool freezeHeld_ = false;
    bool offlineActive_ = false;
};

UI* createUI()
{
    return new MinimalDpfUI();
}

END_NAMESPACE_DISTRHO
