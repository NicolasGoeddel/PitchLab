/*
 * PitchLab - DPF Lab UI implementation: lifecycle, plugin/state bridge, DPF callbacks
 *
 * WP-106: structural split of the former single-file UI implementation.
 * Behaviour, layout, widget IDs and persistence are unchanged.
 */
#include "PitchLabDpfUI.hpp"
#include "PitchLabDpfUIInternal.hpp"

#include "DistrhoUI.hpp"
#include "OpenGL.hpp"
#include "imgui_impl_opengl3.h"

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
#include "pl_midi_types.h"
#include "pl_harmony.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"

START_NAMESPACE_DISTRHO
using namespace pldpf;
using namespace pldpf::ui_detail;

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

    /* WP-94: create the preset directory and seed missing factory presets on
     * UI creation. Disk I/O stays on this message thread. */
    presetMgr_.init();
    presetModalSelected_ = -1;

    lastFrameTime = nowSeconds();
    lastRepaintTime_ = lastFrameTime;
    fetchPlugin();
    /* WP-81g: restore saved window size and tabs when the host hands us the
     * plugin instance directly (standalone / in-process hosts). Hosts that
     * deliver state later hit the stateChanged() path instead. */
    applySavedUiState();
}

PitchLabDpfUI::~PitchLabDpfUI()
{
    if (frameTimerRegistered_)
    {
        getWindow().removeIdleCallback(&frameTimer_);
        frameTimerRegistered_ = false;
    }

    if (plugin != nullptr && freezeHoldActive_)
    {
        plugin->uiSetFreezeHold(false);
        freezeHoldActive_ = false;
    }

    if (plugin != nullptr)
        plugin->telemetry().setUiVisible(false);

    if (context != nullptr)
    {
        ImGui::SetCurrentContext(context);
        viz_.releaseGlResources();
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
        syncActivePresetFromPlugin();
        phaseLockMode_ = clampi(plugin->uiPhaseLock(), 0, 2);
    }
}

void PitchLabDpfUI::syncFromPlugin()
{
    if (plugin == nullptr)
        return;
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
        values[i] = plugin->uiParameterValue(static_cast<uint32_t>(i));
}

// ---------------------------------------------------------------------------
// UI state persistence (WP-81g)
// ---------------------------------------------------------------------------
void PitchLabDpfUI::scheduleSavedWindowRestore()
{
    savedW_ = clampi(savedW_, 760, 3840);
    savedH_ = clampi(savedH_, 640, 2160);

    if (savedW_ == static_cast<int>(getWidth())
        && savedH_ == static_cast<int>(getHeight()))
    {
        pendingWindowRestoreTicks_ = 0;
        return;
    }

    /* Defer setSize() by two uiIdle() ticks:
     * 1. During construction UIExporter is still initializing
     *    (uiData->initializing == true, ClapUI::fUI == nullptr), so an
     *    immediate setSize() only resizes the child view without notifying
     *    the host via CLAP request_resize / VST3 resize_view.
     * 2. In VST3, UIVst3::doIdleStuff() clears fIsResizingFromHost after
     *    the first uiIdle() tick; firing on the second tick avoids having
     *    resize_view() dropped as a host-resize collision.
     * 3. Paired stateChanged("uiWidth"/"uiHeight") calls coalesce into a
     *    single resize request, and any initial host 1140x800 onResize()
     *    cannot overwrite savedW_/savedH_ while this counter is > 0. */
    pendingWindowRestoreTicks_ = 2;
}

void PitchLabDpfUI::applySavedWindowSize()
{
    savedW_ = clampi(savedW_, 760, 3840);
    savedH_ = clampi(savedH_, 640, 2160);

    if (savedW_ == static_cast<int>(getWidth())
        && savedH_ == static_cast<int>(getHeight()))
        return;

    /* The window resize round-trips through onResize(); the guard keeps that
     * callback from reporting the host's own value straight back. */
    applyingHostState_ = true;
    setSize(static_cast<uint>(savedW_), static_cast<uint>(savedH_));
    applyingHostState_ = false;
}

void PitchLabDpfUI::applySavedUiState()
{
    if (plugin == nullptr)
        return;

    savedW_ = clampi(plugin->uiSavedWidth(), 760, 3840);
    savedH_ = clampi(plugin->uiSavedHeight(), 640, 2160);
    savedStageTab_ = clampi(plugin->uiSavedStageTab(), 0, 3);
    savedDeckTab_ = clampi(plugin->uiSavedDeckTab(), 0, DeckCount - 1);
    savedDeckCollapsed_ = clampi(plugin->uiSavedDeckCollapsed(), 0, 1);
    savedPitchZoom_ = clampi(plugin->uiSavedPitchZoom(), 0,
                             pldpf::DpfVizStage::PitchZoomCount - 1);

    viz_.setTab(savedStageTab_);
    viz_.setPitchZoomMode(savedPitchZoom_);
    deckTab_ = savedDeckTab_;
    deckCollapsed_ = (savedDeckCollapsed_ != 0);

    syncActivePresetFromPlugin();
    scheduleSavedWindowRestore();
}

void PitchLabDpfUI::persistUiState()
{
    if (applyingHostState_)
        return;

    char buf[16];

    const int stageTab = clampi(viz_.tab(), 0, 3);
    if (stageTab != savedStageTab_)
    {
        savedStageTab_ = stageTab;
        std::snprintf(buf, sizeof(buf), "%d", stageTab);
        setState("uiStageTab", buf);
    }

    const int deckTab = clampi(deckTab_, 0, DeckCount - 1);
    if (deckTab != savedDeckTab_)
    {
        savedDeckTab_ = deckTab;
        std::snprintf(buf, sizeof(buf), "%d", deckTab);
        setState("uiDeckTab", buf);
    }

    const int collapsed = deckCollapsed_ ? 1 : 0;
    if (collapsed != savedDeckCollapsed_)
    {
        savedDeckCollapsed_ = collapsed;
        std::snprintf(buf, sizeof(buf), "%d", collapsed);
        setState("uiDeckCollapsed", buf);
    }

    /* WP-109: persist the Piano-Roll zoom mode (UI-only, host-readable). */
    const int pitchZoom = clampi(viz_.pitchZoomMode(), 0,
                                 pldpf::DpfVizStage::PitchZoomCount - 1);
    if (pitchZoom != savedPitchZoom_)
    {
        savedPitchZoom_ = pitchZoom;
        std::snprintf(buf, sizeof(buf), "%d", pitchZoom);
        setState("uiPitchZoom", buf);
    }
}

void PitchLabDpfUI::onResize(const ResizeEvent& ev)
{
    UI::onResize(ev);

    /* WP-120 T3 Stage 1: opt-in resize diagnostic (zero cost unless
     * PL_DPF_RESIZE_LOG is set). */
    if (resizeHelper_.enabled())
        resizeHelper_.logEvent("onResize", getWindow().getNativeWindowHandle(),
                               static_cast<int>(getWidth()), static_cast<int>(getHeight()), 0, 0);

    if (applyingHostState_ || pendingWindowRestoreTicks_ > 0)
        return;
    if (plugin == nullptr)
        fetchPlugin();
    if (plugin == nullptr)
        return;

    const int w = clampi(static_cast<int>(ev.size.getWidth()), 760, 3840);
    const int h = clampi(static_cast<int>(ev.size.getHeight()), 640, 2160);
    if (w == savedW_ && h == savedH_)
        return;

    savedW_ = w;
    savedH_ = h;

    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d", w);
    setState("uiWidth", buf);
    std::snprintf(buf, sizeof(buf), "%d", h);
    setState("uiHeight", buf);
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
    const int syncMode =
        static_cast<int>(values[PL_PARAM_DETECTOR_SYNC_MODE] + 0.5f);
    return pl_params_is_structural(static_cast<PL_ParamId>(index), syncMode)
           != 0;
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
    if (!std::isfinite(value))
        value = static_cast<float>(d->def);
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

void PitchLabDpfUI::commitParamValue(int index, float value)
{
    beginParamEdit(index);
    setParamValue(index, value);
    endParamEdit(index);
}

void PitchLabDpfUI::setPhaseLockMode(int mode)
{
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    phaseLockMode_ = mode;
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d", mode);
    setState("phaseLockMode", buf);
    if (plugin != nullptr)
        plugin->uiSetPhaseLock(mode);
}

// ---------------------------------------------------------------------------
// Root frame
// ---------------------------------------------------------------------------
void PitchLabDpfUI::updateOfflineBounceState()
{
    const bool nowOffline = (plugin != nullptr) && plugin->telemetry().isOfflineBounce();
    if (nowOffline == offlineBounceActive_) return;

    offlineBounceActive_ = nowOffline;
    if (nowOffline) {
        /* Release any active hold/edit gesture cleanly on bounce entry. */
        if (plugin != nullptr && freezeHoldActive_) {
            plugin->uiSetFreezeHold(false);
            freezeHoldActive_ = false;
        }
        freezeHoldFrame_ = false;
        editBoxParam_ = -1;
        editBoxJustOpened_ = false;
        focusedSliderParam_ = -1;
    }
    /* Force immediate visual transition into / out of the overlay. */
    lastRepaintTime_ = 0.0;
    requestThrottledRepaint();
}

void PitchLabDpfUI::buildUi()
{
    ImGuiIO& io = ImGui::GetIO();

    /* WP-114c: accumulate the Freeze hold state across QuickBar and deck so
     * an open Freeze & Env deck can never cancel a QuickBar hold. */
    freezeHoldFrame_ = false;

    /* Paket I.4b: end the double-click reset suppression as soon as the mouse
     * button is released. */
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
        sliderResetSuppressParam_ = -1;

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

    updateOfflineBounceState();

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

    /* Paket I.4: clear keyboard focus on Escape or a click on empty space. */
    if (ImGui::IsKeyPressed(ImGuiKey_Escape))
    {
        focusedSliderParam_ = -1;
        editBoxParam_ = -1;
        editBoxJustOpened_ = false;
    }
    else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)
             && !ImGui::IsAnyItemHovered())
        focusedSliderParam_ = -1;

    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 win = io.DisplaySize;
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), win, t.bgOuter);

    const float pad = kOuterPad;
    const float headerH = 50.0f;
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
    /* WP-81d: +14 px fuer das 2x4-Custom-Choir-Grid plus Snap/Pull/Avoid.
     * WP-81e: +36 px fuer die zusaetzliche Choir-Motion-Zeile, damit alle
     * sechs Deck-Tabs bei 1140x800 ohne Scrollbalken bleiben. */
    const float deckPreferred = 312.0f;
    /* On short windows the parameter deck needs the height more than the
     * visualization: keep the harmony cards free of scrollbars at 760x640. */
    const float minStage = (win.y < 700.0f) ? 120.0f : 230.0f;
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

    if (plugin != nullptr && freezeHoldFrame_ != freezeHoldActive_)
    {
        plugin->uiSetFreezeHold(freezeHoldFrame_);
        freezeHoldActive_ = freezeHoldFrame_;
    }

    drawHelpModal();
    drawMatrixModal();
    drawPresetsModal();

    if (offlineBounceActive_) {
        ImGui::SetCursorScreenPos(ImVec2(0.0f, 0.0f));
        ImGui::InvisibleButton("##offlineBounceBlocker", win);
        drawOfflineBounceOverlay(win);
    }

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
    pldpf::imguiGlUseProgram(0u);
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

    /* WP-81g: persist tab / deck-collapse changes made by the user this
     * frame. Window size is reported from onResize() instead. */
    persistUiState();

    ImGui::Render();
    if (ImDrawData* const drawData = ImGui::GetDrawData()) {
        if (resizeHelper_.enabled()) {
            int vp[4] = {0, 0, 0, 0};
            pldpf::imguiGlGetViewport(vp);
            resizeHelper_.logEvent("onDisplay", getWindow().getNativeWindowHandle(),
                                   static_cast<int>(getWidth()), static_cast<int>(getHeight()),
                                   vp[2], vp[3]);
        }
        ImGui_ImplOpenGL3_RenderDrawData(drawData);
    }

#ifdef DGL_USE_OPENGL3
    pldpf::imguiGlUseProgram(gl3.program);
#endif
}

void PitchLabDpfUI::uiIdle()
{
    if (pendingWindowRestoreTicks_ > 0)
    {
        --pendingWindowRestoreTicks_;
        if (pendingWindowRestoreTicks_ == 0)
            applySavedWindowSize();
    }

    updateOfflineBounceState();
    if (resizeHelper_.enabled())
        resizeHelper_.logEvent("uiIdle", getWindow().getNativeWindowHandle(),
                               static_cast<int>(getWidth()), static_cast<int>(getHeight()), 0, 0);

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

    /* WP-120: 10 Hz while an offline bounce is active, 60 Hz otherwise.
     * The 16 ms window timer fires slightly before the exact 16.67 ms budget;
     * a 1 ms tolerance prevents a 30 Hz beat (every second tick). */
    const double interval = offlineBounceActive_ ? 0.10 : (kFrameIntervalSec - 0.001);
    if (now - lastRepaintTime_ >= interval) {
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
    /* WP-120: input lock during an offline bounce; no forwarding, no repaint. */
    if (offlineBounceActive_) return true;
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    applyModifiers(ev.mod);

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
    if (offlineBounceActive_) return true;
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    applyModifiers(ev.mod);
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(ev.pos.getX()),
                                    static_cast<float>(ev.pos.getY()));
    requestThrottledRepaint();
    return true;
}

bool PitchLabDpfUI::onScroll(const ScrollEvent& ev)
{
    if (offlineBounceActive_) return true;
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    applyModifiers(ev.mod);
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
    if (offlineBounceActive_) return true;
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    applyModifiers(ev.mod);
    handleKey(ev.key, ev.press);
    requestThrottledRepaint();
    return true;
}

bool PitchLabDpfUI::onCharacterInput(const CharacterInputEvent& ev)
{
    if (offlineBounceActive_) return true;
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
    if (key == nullptr)
        return;

    const int parsed = (value != nullptr) ? std::atoi(value) : 0;

    if (std::strcmp(key, "activePreset") == 0)
    {
        activePresetName_ = (value != nullptr) ? value : "";
        activePresetName_ = DpfPresetManager::trim(activePresetName_);
        if (!activePresetName_.empty()
            && presetMgr_.findByName(activePresetName_) == nullptr)
            activePresetName_.clear();
        presetModalSelected_ = activePresetIndex();
        requestThrottledRepaint();
        return;
    }

    if (std::strcmp(key, "uiWidth") == 0)
    {
        savedW_ = clampi(parsed, 760, 3840);
        scheduleSavedWindowRestore();
    }
    else if (std::strcmp(key, "uiHeight") == 0)
    {
        savedH_ = clampi(parsed, 640, 2160);
        scheduleSavedWindowRestore();
    }
    else if (std::strcmp(key, "uiStageTab") == 0)
    {
        savedStageTab_ = clampi(parsed, 0, 3);
        viz_.setTab(savedStageTab_);
    }
    else if (std::strcmp(key, "uiDeckTab") == 0)
    {
        savedDeckTab_ = clampi(parsed, 0, DeckCount - 1);
        deckTab_ = savedDeckTab_;
    }
    else if (std::strcmp(key, "uiDeckCollapsed") == 0)
    {
        savedDeckCollapsed_ = clampi(parsed, 0, 1);
        deckCollapsed_ = (savedDeckCollapsed_ != 0);
    }
    else if (std::strcmp(key, "uiPitchZoom") == 0)
    {
        savedPitchZoom_ = clampi(parsed, 0,
                                 pldpf::DpfVizStage::PitchZoomCount - 1);
        viz_.setPitchZoomMode(savedPitchZoom_);
    }
    else if (std::strcmp(key, "phaseLockMode") == 0)
    {
        phaseLockMode_ = clampi(parsed, 0, 2);
    }
    else
        return;  /* parameter / schema states: nothing to apply here */

    requestThrottledRepaint();
}

UI* createUI()
{
    return new PitchLabDpfUI();
}

END_NAMESPACE_DISTRHO
