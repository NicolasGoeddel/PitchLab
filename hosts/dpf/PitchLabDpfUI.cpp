/*
 * PitchLab - minimal Dear ImGui shell UI (Package I, Step 1).
 */
#include "PitchLabDpfUI.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "DistrhoUI.hpp"
#include "OpenGL.hpp"
#include "imgui_impl_opengl3.h"
#include "pl_buildinfo.h"

START_NAMESPACE_DISTRHO

namespace {

const ImVec4 kAccent(0.176f, 0.831f, 0.749f, 1.0f);   // #2dd4bf
const ImVec4 kMuted(0.55f, 0.60f, 0.66f, 1.0f);

void noteName(int note, char* out, size_t size)
{
    static const char* const names[12] =
        { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    if (note < 0 || note > 127)
    {
        std::snprintf(out, size, "-");
        return;
    }
    std::snprintf(out, size, "%s%d", names[note % 12], note / 12 - 1);
}

ImGuiKey mapDpfKey(uint key)
{
    if (key >= 'a' && key <= 'z') return static_cast<ImGuiKey>(ImGuiKey_A + (key - 'a'));
    if (key >= 'A' && key <= 'Z') return static_cast<ImGuiKey>(ImGuiKey_A + (key - 'A'));
    if (key >= '0' && key <= '9') return static_cast<ImGuiKey>(ImGuiKey_0 + (key - '0'));

    switch (key)
    {
    case DGL_NAMESPACE::kKeyBackspace: return ImGuiKey_Backspace;
    case DGL_NAMESPACE::kKeyTab:       return ImGuiKey_Tab;
    case DGL_NAMESPACE::kKeyEnter:     return ImGuiKey_Enter;
    case DGL_NAMESPACE::kKeyEscape:    return ImGuiKey_Escape;
    case DGL_NAMESPACE::kKeyDelete:    return ImGuiKey_Delete;
    case DGL_NAMESPACE::kKeySpace:     return ImGuiKey_Space;
    case DGL_NAMESPACE::kKeyHome:      return ImGuiKey_Home;
    case DGL_NAMESPACE::kKeyEnd:       return ImGuiKey_End;
    case DGL_NAMESPACE::kKeyLeft:      return ImGuiKey_LeftArrow;
    case DGL_NAMESPACE::kKeyRight:     return ImGuiKey_RightArrow;
    case DGL_NAMESPACE::kKeyUp:        return ImGuiKey_UpArrow;
    case DGL_NAMESPACE::kKeyDown:      return ImGuiKey_DownArrow;
    default:                           return ImGuiKey_None;
    }
}

} // namespace

PitchLabDpfUI::PitchLabDpfUI()
    : UI(DISTRHO_UI_DEFAULT_WIDTH, DISTRHO_UI_DEFAULT_HEIGHT)
{
    setGeometryConstraints(800, 520, false, false);

    IMGUI_CHECKVERSION();
    context = ImGui::CreateContext();
    ImGui::SetCurrentContext(context);

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.DisplaySize = ImVec2(static_cast<float>(DISTRHO_UI_DEFAULT_WIDTH),
                            static_cast<float>(DISTRHO_UI_DEFAULT_HEIGHT));

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0.0f;
    style.FrameRounding  = 4.0f;
    style.GrabRounding   = 4.0f;
    style.WindowPadding  = ImVec2(12.0f, 10.0f);
    style.ItemSpacing    = ImVec2(8.0f, 6.0f);

    ImVec4* const col = style.Colors;
    col[ImGuiCol_WindowBg]       = ImVec4(0.051f, 0.067f, 0.090f, 1.0f);  // #0d1117
    col[ImGuiCol_ChildBg]        = ImVec4(0.086f, 0.106f, 0.133f, 1.0f);  // #161b22
    col[ImGuiCol_FrameBg]        = ImVec4(0.086f, 0.106f, 0.133f, 1.0f);
    col[ImGuiCol_FrameBgHovered] = ImVec4(0.13f, 0.16f, 0.20f, 1.0f);
    col[ImGuiCol_Button]         = ImVec4(0.11f, 0.14f, 0.18f, 1.0f);
    col[ImGuiCol_ButtonHovered]  = ImVec4(0.16f, 0.22f, 0.27f, 1.0f);
    col[ImGuiCol_SliderGrab]     = kAccent;
    col[ImGuiCol_CheckMark]      = kAccent;
    col[ImGuiCol_Tab]            = ImVec4(0.086f, 0.106f, 0.133f, 1.0f);
    col[ImGuiCol_TabHovered]     = ImVec4(0.16f, 0.22f, 0.27f, 1.0f);
    col[ImGuiCol_TabSelected]    = ImVec4(0.11f, 0.20f, 0.22f, 1.0f);
    col[ImGuiCol_Header]         = ImVec4(0.11f, 0.14f, 0.18f, 1.0f);

    /* Default font is sufficient for Step 1. */
    io.Fonts->AddFontDefault();

    ImGui_ImplOpenGL3_Init("#version 150");

    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        values[i] = (d != nullptr) ? static_cast<float>(d->def) : 0.0f;
    }

    lastFrameTime = nowSeconds();
    fetchPlugin();
}

PitchLabDpfUI::~PitchLabDpfUI()
{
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
// Drawing
// ---------------------------------------------------------------------------

void PitchLabDpfUI::onDisplay()
{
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

    const double t = nowSeconds();
    double dt = t - lastFrameTime;
    lastFrameTime = t;
    if (dt <= 0.0 || dt > 0.25)
        dt = 1.0 / 60.0;
    io.DeltaTime = static_cast<float>(dt);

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
    repaint();
}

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

    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const bool open = ImGui::Begin("PitchLab##root", nullptr, flags);
    ImGui::PopStyleVar();

    if (open)
    {
        drawStatusBar();
        ImGui::Separator();

        if (ImGui::BeginTabBar("##tabs"))
        {
            if (ImGui::BeginTabItem("Engine"))
            {
                drawEngineTab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Formant & Beatbox"))
            {
                drawFormantTab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Pitch & Mix"))
            {
                drawPitchMixTab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("MIDI & Expression"))
            {
                drawMidiTab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Detection"))
            {
                drawDetectionTab();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();
}

void PitchLabDpfUI::drawStatusBar()
{
    PL_UiState st {};
    bool haveState = false;
    if (plugin != nullptr)
        haveState = plugin->telemetry().getUi(st);

    ImGui::TextColored(kAccent, "PitchLab");
    ImGui::SameLine();
    ImGui::TextColored(kMuted, "v%s  %s%s", PL_BUILD_VERSION, PL_BUILD_GIT_HASH,
                       PL_BUILD_GIT_DIRTY ? " (dirty)" : "");
    ImGui::SameLine();
    const double sr = (plugin != nullptr) ? plugin->uiSampleRate() : 48000.0;
    ImGui::TextColored(kMuted, "  %.0f Hz", sr);

    char note[16];
    if (haveState && st.voiced)
    {
        noteName(st.note, note, sizeof(note));
        ImGui::TextColored(kAccent, "f0 %.1f Hz   %s   %+.1f ct   conf %.2f",
                           st.f0, note, st.cents, st.confidence);
    }
    else if (haveState)
    {
        ImGui::TextColored(kMuted, "f0 ---   unvoiced   conf %.2f", st.confidence);
    }
    else
    {
        ImGui::TextColored(kMuted, "f0 ---   (no telemetry)");
    }

    /* Motor + latency + voices. */
    const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
    const char* motorName = pl_params_choice_label(PL_PARAM_ENGINE_MOTOR, motor);
    if (motorName == nullptr) motorName = "-";

    const uint32_t lat = (plugin != nullptr) ? plugin->uiReportedLatency() : 0u;
    const double latMs = (sr > 0.0) ? (1000.0 * static_cast<double>(lat) / sr) : 0.0;

    ImGui::Text("Motor: %s", motorName);
    ImGui::SameLine();
    ImGui::Text("Latency: %u smp (%.1f ms)", lat, latMs);

    if (haveState)
    {
        ImGui::SameLine();
        ImGui::Text("Voices: %d / %d", st.activeVoices,
                    static_cast<int>(values[PL_PARAM_MAX_VOICES] + 0.5f));
    }

    if (haveState)
    {
        if (st.refActive)
            ImGui::Text("Input 2: active%s  f0 %.1f Hz", st.refVoiced ? " / voiced" : "", st.refF0);
        else
            ImGui::TextColored(kMuted, "Input 2: inactive");
    }

    /* Peak meters. */
    if (plugin != nullptr)
    {
        const float pin = plugin->telemetry().getPeakIn();
        const float pout = plugin->telemetry().getPeakOut();
        ImGui::Text("In");
        ImGui::SameLine();
        ImGui::ProgressBar(pin, ImVec2(180.0f, 0.0f));
        ImGui::SameLine();
        ImGui::Text("Out");
        ImGui::SameLine();
        ImGui::ProgressBar(pout, ImVec2(180.0f, 0.0f));
    }
}

// ---------------------------------------------------------------------------
// Parameter widgets
// ---------------------------------------------------------------------------

bool PitchLabDpfUI::paramEnabled(int index) const
{
    const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
    const int source = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
    const int reference = static_cast<int>(values[PL_PARAM_PITCH_REFERENCE] + 0.5f);

    switch (index)
    {
    case PL_PARAM_PSYNC_WINDOW_MS:
        return motor == 2;  // Pitch-Sync FFT
    case PL_PARAM_MULTIRES_SHORT_FFT:
    case PL_PARAM_MULTIRES_SPLIT_HZ:
        return motor == 4;  // Multi-Res FFT
    /* Formant mode and model select the LPC stage in the voice pool and are
     * motor-independent (the LPC stage encloses whichever motor is active).
     * Only the PSOLA-specific formant controls stay tied to PSOLA. */
    case PL_PARAM_FORMANT_SHIFT:
    case PL_PARAM_FORMANT_MIX:
        return motor == 1;  // PSOLA (PRESERVE path)
    case PL_PARAM_LPC_ORDER:
        return motor == 1;  // PSOLA
    case PL_PARAM_PITCH_REFERENCE:
        return source == 2 || source == 3;  // MIDI modes
    case PL_PARAM_FIXED_REFERENCE_NOTE:
        return (source == 2 || source == 3) && reference == 2;
    default:
        return true;
    }
}

bool PitchLabDpfUI::drawChoiceParam(int index, const char* const* items, int count)
{
    if (count <= 0 || items == nullptr)
        return false;

    const PL_ParamDesc* const d = pl_params_at(index);
    if (d == nullptr)
        return false;

    int current = static_cast<int>(values[index] + 0.5f);
    if (current < 0) current = 0;
    if (current >= count) current = count - 1;

    bool changed = false;
    if (ImGui::Combo(d->label, &current, items, count))
    {
        values[index] = static_cast<float>(current);
        setParameterValue(static_cast<uint32_t>(index), static_cast<float>(current));
        changed = true;
    }
    return changed;
}

bool PitchLabDpfUI::drawParam(int index)
{
    const PL_ParamDesc* const d = pl_params_at(index);
    if (d == nullptr)
        return false;

    const bool enabled = paramEnabled(index);
    if (!enabled)
        ImGui::BeginDisabled();

    bool changed = false;

    switch (d->type)
    {
    case PL_PARAM_BOOL:
    {
        bool b = values[index] > 0.5f;
        if (ImGui::Checkbox(d->label, &b))
        {
            values[index] = b ? 1.0f : 0.0f;
            setParameterValue(static_cast<uint32_t>(index), values[index]);
            changed = true;
        }
        break;
    }
    case PL_PARAM_CHOICE:
        changed = drawChoiceParam(index, d->choices, d->nChoices);
        break;
    case PL_PARAM_INT:
    {
        int v = static_cast<int>(std::lround(values[index]));
        if (ImGui::SliderInt(d->label, &v, static_cast<int>(d->min), static_cast<int>(d->max)))
        {
            values[index] = static_cast<float>(v);
            setParameterValue(static_cast<uint32_t>(index), values[index]);
            changed = true;
        }
        break;
    }
    case PL_PARAM_FLOAT:
    default:
    {
        float v = values[index];
        char fmt[32];
        std::snprintf(fmt, sizeof(fmt), "%%.2f %s", (d->unit != nullptr) ? d->unit : "");
        if (ImGui::SliderFloat(d->label, &v, static_cast<float>(d->min),
                               static_cast<float>(d->max), fmt))
        {
            values[index] = v;
            setParameterValue(static_cast<uint32_t>(index), v);
            changed = true;
        }
        break;
    }
    }

    if (ImGui::IsItemActivated())
        editParameter(static_cast<uint32_t>(index), true);
    if (ImGui::IsItemDeactivatedAfterEdit())
        editParameter(static_cast<uint32_t>(index), false);

    /* Multi-Res: Auto button resets the short-FFT choice to 0 (Auto). */
    if (index == PL_PARAM_MULTIRES_SHORT_FFT && enabled)
    {
        ImGui::SameLine();
        if (ImGui::Button("Auto##multiRes"))
        {
            values[index] = 0.0f;
            setParameterValue(static_cast<uint32_t>(index), 0.0f);
            changed = true;
        }
    }

    if (!enabled)
        ImGui::EndDisabled();

    return changed;
}

// ---------------------------------------------------------------------------
// Tabs
// ---------------------------------------------------------------------------

void PitchLabDpfUI::drawEngineTab()
{
    ImGui::PushItemWidth(260.0f);
    drawParam(PL_PARAM_ENGINE_MOTOR);
    drawParam(PL_PARAM_FFT_SIZE);
    drawParam(PL_PARAM_OVERSAMPLING);

    int phaseLock = (plugin != nullptr) ? plugin->uiPhaseLock() : 1;
    const char* const phaseItems[] = { "Aus", "Phase-Lock", "Gebiet" };
    if (ImGui::Combo("Phase-Lock", &phaseLock, phaseItems, 3))
    {
        if (plugin != nullptr)
            plugin->uiSetPhaseLock(phaseLock);
    }

    drawParam(PL_PARAM_PSYNC_WINDOW_MS);
    drawParam(PL_PARAM_MULTIRES_SHORT_FFT);
    drawParam(PL_PARAM_MULTIRES_SPLIT_HZ);
    ImGui::PopItemWidth();
}

void PitchLabDpfUI::drawFormantTab()
{
    ImGui::PushItemWidth(260.0f);
    drawParam(PL_PARAM_FORMANT_MODE);
    drawParam(PL_PARAM_FORMANT_MODEL);
    drawParam(PL_PARAM_FORMANT_SHIFT);
    drawParam(PL_PARAM_FORMANT_MIX);
    drawParam(PL_PARAM_LPC_ORDER);
    drawParam(PL_PARAM_BEATBOX_BYPASS);
    ImGui::PopItemWidth();
}

void PitchLabDpfUI::drawPitchMixTab()
{
    ImGui::PushItemWidth(260.0f);
    drawParam(PL_PARAM_PITCH_SOURCE);
    drawParam(PL_PARAM_PITCH_REFERENCE);
    drawParam(PL_PARAM_FIXED_REFERENCE_NOTE);
    drawParam(PL_PARAM_PITCH_SEMITONES);
    drawParam(PL_PARAM_GLIDE_MS);
    drawParam(PL_PARAM_MAX_VOICES);
    drawParam(PL_PARAM_VOICE_MIX);
    drawParam(PL_PARAM_SPREAD);
    drawParam(PL_PARAM_DRY_WET);
    ImGui::PopItemWidth();
}

void PitchLabDpfUI::drawMidiTab()
{
    ImGui::PushItemWidth(260.0f);
    drawParam(PL_PARAM_PITCH_WHEEL_RANGE);
    drawParam(PL_PARAM_VELOCITY_DEPTH);
    drawParam(PL_PARAM_MOD_DEPTH_CENTS);
    drawParam(PL_PARAM_AFTERTOUCH_MODE);
    drawParam(PL_PARAM_MIDI_OUT_ENABLED);
    drawParam(PL_PARAM_BEND_RANGE);
    drawParam(PL_PARAM_VELOCITY_FLOOR);
    drawParam(PL_PARAM_VELOCITY_CEILING);
    ImGui::PopItemWidth();
}

void PitchLabDpfUI::drawDetectionTab()
{
    ImGui::PushItemWidth(260.0f);
    drawParam(PL_PARAM_A4);
    drawParam(PL_PARAM_PITCH_MIN_HZ);
    drawParam(PL_PARAM_PITCH_MAX_HZ);
    drawParam(PL_PARAM_CONFIDENCE_GATE);
    drawParam(PL_PARAM_PITCH_THRESHOLD);
    drawParam(PL_PARAM_TRACKING_RESPONSIVENESS);
    ImGui::PopItemWidth();
}

// ---------------------------------------------------------------------------
// Input + host callbacks
// ---------------------------------------------------------------------------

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
    const ImGuiKey k = mapDpfKey(key);
    if (k != ImGuiKey_None)
        ImGui::GetIO().AddKeyEvent(k, press);
}

bool PitchLabDpfUI::onMouse(const MouseEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);

    int button = -1;
    if (ev.button == 1) button = 0;       // left
    else if (ev.button == 3) button = 2;  // middle
    else if (ev.button == 2) button = 1;  // right

    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(static_cast<float>(ev.pos.getX()), static_cast<float>(ev.pos.getY()));
    if (button >= 0)
        io.AddMouseButtonEvent(button, ev.press);
    return true;
}

bool PitchLabDpfUI::onMotion(const MotionEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(ev.pos.getX()),
                                    static_cast<float>(ev.pos.getY()));
    return true;
}

bool PitchLabDpfUI::onScroll(const ScrollEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(static_cast<float>(ev.pos.getX()), static_cast<float>(ev.pos.getY()));
    io.AddMouseWheelEvent(static_cast<float>(ev.delta.getX()),
                          static_cast<float>(ev.delta.getY()));
    return true;
}

bool PitchLabDpfUI::onKeyboard(const KeyboardEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    applyModifiers(ev.mod);
    handleKey(ev.key, ev.press);
    return true;
}

bool PitchLabDpfUI::onCharacterInput(const CharacterInputEvent& ev)
{
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    ImGui::GetIO().AddInputCharacter(static_cast<unsigned int>(ev.character));
    return true;
}

void PitchLabDpfUI::parameterChanged(uint32_t index, float value)
{
    if (index < static_cast<uint32_t>(PL_PARAM_COUNT))
        values[index] = value;
}

void PitchLabDpfUI::stateChanged(const char* key, const char* value)
{
    (void)key;
    (void)value;
    /* The plugin keeps phaseLockMode authoritative; the UI reads it directly. */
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
