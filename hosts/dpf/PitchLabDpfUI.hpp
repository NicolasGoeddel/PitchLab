/*
 * PitchLab - DPF Lab UI (Package I, Step 2).
 *
 * Five-zone layout from docs/UI/pitchlab_ui_prototype_dpf_nanovg_konzept.html:
 * header, interactive 7-card signal chain, 4-tab visualization stage,
 * always-visible quick bar and contextual module deck.
 */
#ifndef PL_DPF_UI_HPP_INCLUDED
#define PL_DPF_UI_HPP_INCLUDED

#include <cstddef>
#include <cstdint>
#include <string>

#include "DistrhoUI.hpp"
#include "imgui.h"

#include "DpfPresets.hpp"
#include "DpfVizStage.hpp"
#include "DpfX11ResizeHelper.hpp"
#include "PitchLabDpfPlugin.hpp"

START_NAMESPACE_DISTRHO

class PitchLabDpfUI : public UI, public pldpf::DpfVizHost
{
public:
    PitchLabDpfUI();
    ~PitchLabDpfUI() override;

protected:
    /* --- drawing -------------------------------------------------------- */
    void onDisplay() override;
    void uiIdle() override;

    /* --- window resize (WP-81g: persist geometry) ----------------------- */
    void onResize(const ResizeEvent& ev) override;

    /* --- input ---------------------------------------------------------- */
    bool onMouse(const MouseEvent& ev) override;
    bool onMotion(const MotionEvent& ev) override;
    bool onScroll(const ScrollEvent& ev) override;
    bool onKeyboard(const KeyboardEvent& ev) override;
    bool onCharacterInput(const CharacterInputEvent& ev) override;

    /* --- host -> UI ----------------------------------------------------- */
    void parameterChanged(uint32_t index, float value) override;
    void stateChanged(const char* key, const char* value) override;

    /* --- pldpf::DpfVizHost ---------------------------------------------- */
    const DpfTelemetryBridge* vizTelemetry() const override;
    double vizSampleRate() const override;
    float  vizParam(int index) const override;
    void   vizSetParam(int index, float value) override;
    void   vizBeginEdit(int index) override;
    void   vizEndEdit(int index) override;
    void   vizPreviewNote(int note, bool on) override;

private:
    enum DeckTab
    {
        DeckEngine = 0,
        DeckFormant,
        DeckHarmony,   /* WP-81a */
        DeckHumanize,  /* WP-82 */
        DeckVoices,
        DeckMidi,
        DeckDetection,
        DeckFreeze,    /* WP-114: appended so saved 0..6 stay valid */
        DeckCount
    };

    void buildUi();
    void drawHeader(ImVec2 pos, ImVec2 size);
    void drawChain(ImVec2 pos, ImVec2 size);
    void drawQuickBar(ImVec2 pos, ImVec2 size);
    void drawDeck(ImVec2 pos, ImVec2 size);
    /* WP-106: per-tab deck drawers (formerly one drawDeckTabContent()). */
    void drawDeckEngine(ImVec2 pos, ImVec2 size);
    void drawDeckFormant(ImVec2 pos, ImVec2 size);
    void drawDeckHarmony(ImVec2 pos, ImVec2 size);
    void drawDeckHumanize(ImVec2 pos, ImVec2 size);
    void drawDeckVoices(ImVec2 pos, ImVec2 size);
    void drawDeckMidi(ImVec2 pos, ImVec2 size);
    void drawDeckDetection(ImVec2 pos, ImVec2 size);
    void drawDeckFreeze(ImVec2 pos, ImVec2 size);
    void drawHelpModal();
    void drawMatrixModal();
    void drawPresetsModal();

    /* WP-120: offline-bounce overlay, analyzer/input pause state. */
    void updateOfflineBounceState();
    void drawOfflineBounceOverlay(ImVec2 winSize);

    /* WP-94: preset bar / modal actions. All disk I/O stays on this
     * UI/message thread; none of these are called from the audio path. */
    bool isPresetDirty() const;
    void activatePreset(int index);
    void saveActivePreset();
    void stepPreset(int delta);
    void openPresetsModal(bool createMode, bool fromPlus);
    void syncActivePresetFromPlugin();
    int activePresetIndex() const;
    const pldpf::DpfPreset* selectedPreset() const;

    /* Cards / parameter controls. */
    bool beginCard(const char* id, ImVec2 pos, ImVec2 size, const char* title,
                   ImU32 ledColor, const char* badgeText, ImU32 badgeColor);
    void endCard();
    void drawParamControl(int index, ImU32 color, float width);
    void drawParamLabel(int index, ImVec2 rowPos, float labelWidth);
    void paramValueText(int index, char* out, std::size_t n) const;
    const char* paramContextHint(int index) const;
    void beginParamEdit(int index);
    void endParamEdit(int index);
    /* Brackets a discrete one-click parameter change (segmented, combo, bool,
     * reset/preset/mode buttons) as exactly one host edit gesture. Continuous
     * drag controls keep their own begin/edit/end sequence. */
    void commitParamValue(int index, float value);
    void drawLabeledSegmented(const char* label, int index, ImU32 color,
                              float width, const char* const* items = nullptr,
                              int itemCount = 0);
    void drawLabeledCombo(const char* label, int index, ImU32 color,
                          float width);
    void drawLabeledSlider(const char* label, int index, ImU32 color,
                           float width, const char* fmt = nullptr);
    void drawMotorCombo(float width);

    bool paramEnabled(int index) const;
    float cardContentWidth() const;
    bool isStructural(int index) const;
    bool isSwapParam(int index) const;
    const char* choiceLabel(int index) const;
    void setParamValue(int index, float value);
    void setPhaseLockMode(int mode);
    void flashSwap();

    /* WP-81g: UI state persistence (window size, stage tab, deck tab and
     * deck collapse) via the host-readable plugin states. */
    void applySavedUiState();
    void persistUiState();
    void scheduleSavedWindowRestore();
    void applySavedWindowSize();

    void syncFromPlugin();
    void fetchPlugin();
    double nowSeconds() const;
    void applyModifiers(uint mod);
    void handleKey(uint key, bool press);

    /* 60 Hz frame pacing: one window timer wakes the loop, all other paths
     * (idle, mouse, keyboard, host parameter changes) only request a frame if
     * the 16.67 ms budget has elapsed. */
    static constexpr double kTargetFps        = 60.0;
    static constexpr double kFrameIntervalSec = 1.0 / kTargetFps;
    struct FrameTimer : DGL_NAMESPACE::IdleCallback
    {
        explicit FrameTimer(PitchLabDpfUI& uiRef) : owner(uiRef) {}
        void idleCallback() override { owner.requestThrottledRepaint(); }
        PitchLabDpfUI& owner;
    };
    FrameTimer frameTimer_{*this};
    bool frameTimerRegistered_ = false;
    void requestThrottledRepaint();

    PitchLabDpfPlugin* plugin = nullptr;
    ImGuiContext* context = nullptr;

    float values[PL_PARAM_COUNT];
    /* WP-99b: letzter aktiver Halbton-Offset je Fixed-Stack-Slot. So stellt
     * ein Aus-/Einschalten des Vn-Toggles den vorherigen Wert wieder her. */
    int stackLastActiveOffset_[PL_STACK_MAX_SLOTS] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    /* WP-99c: letzte Humanize-Tiefe > 0, damit der Card-4-Toggle beim
     * Einschalten den vorherigen Wert wiederherstellt (Default 50 %). */
    float humanizeLastNonZero_ = 50.0f;
    /* WP-99c: optionaler, engerer Zeilenabstand fuer dichte Karten
     * (VOCAL CHARACTER mit sechs Slidern); 0 = Standard. */
    float rowPitchOverride_ = 0.0f;
    uint lastModifiers = 0;
    double lastFrameTime = 0.0;
    double lastRepaintTime_ = 0.0;
    double lastRepaintRequest_ = 0.0;
    bool repaintScheduled_ = false;
    /* WP-120: true while the host renders faster than real time; pauses the
     * 60 Hz UI rate, locks input and shows the offline-bounce overlay. */
    bool offlineBounceActive_ = false;

    int  deckTab_ = DeckEngine;
    /* A6: host-visible phaseLockMode (0..2) mirrored from the plugin/state via
     * UI::setState instead of direct-access writes. */
    int  phaseLockMode_ = 1;
    /* WP-97: Detection-Deck-Sub-Tab (0 = Input 1 Main, 1 = Input 2 Sidechain). */
    int  detSubTab_ = 0;
    bool deckCollapsed_ = false; /* Deck reduced to its 42 px tab strip */
    /* WP-114: Quick-Bar hold-to-record button state (Phrase Hold Rec). */
    bool freezeHoldActive_ = false;
    /* WP-114c: per-frame OR of QuickBar and Freeze-deck hold buttons. */
    bool freezeHoldFrame_ = false;
    /* Paket I.4: DAW-grade slider ergonomics. */
    int  focusedSliderParam_ = -1;
    int  editBoxParam_ = -1;
    char editBoxBuf_[48] = {};
    bool editBoxJustOpened_ = false;
    /* WP-116: whole-semitone drag accumulator for PL_PARAM_PITCH_SEMITONES
     * (Shift/Ctrl switches to fine cent tuning, re-anchored on entry). */
    float pitchSliderDragRaw_ = 0.0f;
    bool  pitchSliderWasFine_ = false;
    /* Paket I.4b: after a double-click reset the slider must not drag the
     * value back while the mouse button is still held. This holds the reset
     * parameter until the left button is released. */
    int  sliderResetSuppressParam_ = -1;
    int  chainActive_ = 4;       /* Pitch Engine card initially highlighted */
    bool helpOpen_ = false;
    bool matrixOpen_ = false;

    /* WP-94: JSON-backed preset manager and header/modal state. */
    enum PresetModalMode
    {
        ModalNormal = 0,
        ModalCreate,
        ModalRename
    };
    pldpf::DpfPresetManager presetMgr_;
    std::string activePresetName_;
    bool presetsOpen_ = false;
    bool presetsJustOpened_ = false;
    PresetModalMode presetModalSubMode_ = ModalNormal;
    bool presetModalFocusInput_ = false;
    bool presetModalOpenedFromPlus_ = false;
    int presetModalSelected_ = -1;
    char presetNameBuf_[128] = {};
    /* Paket I.4b: 1-frame guard so the opening click never dismisses the
     * modal via the new click-outside handler. */
    bool helpJustOpened_ = false;
    bool matrixJustOpened_ = false;
    int  helpTab_ = DeckEngine;

    double swapFlashUntil_ = 0.0;
    uint32_t lastReportedLatency_ = 0;

    /* WP-81g: last values reported to / received from the host state.
     * applyingHostState_ suppresses the save path while the size is being
     * applied from stateChanged() or deferred startup restore.
     * pendingWindowRestoreTicks_ defers setSize() until UIExporter is live
     * and the host's initial resize pass has settled (CLAP/VST3/LV2). */
    int  savedW_ = DISTRHO_UI_DEFAULT_WIDTH;
    int  savedH_ = DISTRHO_UI_DEFAULT_HEIGHT;
    int  savedStageTab_ = 1;
    int  savedDeckTab_ = 0;
    int  savedDeckCollapsed_ = 0;
    int  savedPitchZoom_ = 0;  /* WP-109: DpfVizStage::PitchZoomFit */
    bool applyingHostState_ = false;
    int  pendingWindowRestoreTicks_ = 0;

    PL_UiState ui_ {};
    bool haveUi_ = false;

    /* WP-99d: UI-only Bewegungs-Schweif der 16-Stimmen-Swarm-Anzeige.
     * Reine Zeichenhistorie auf dem UI-Thread, kein Audio-Zugriff. */
    static constexpr int kSwarmTrailLen = 10;
    float swarmTrailX_[PL_HUMANIZE_MAX_VOICES][kSwarmTrailLen] = {};
    float swarmTrailY_[PL_HUMANIZE_MAX_VOICES][kSwarmTrailLen] = {};
    int   swarmTrailCount_[PL_HUMANIZE_MAX_VOICES] = {};
    int   swarmTrailHead_[PL_HUMANIZE_MAX_VOICES] = {};

    pldpf::DpfVizStage viz_;

    /* WP-120 T3 Stage 1: opt-in X11/GLX resize probe (zero cost when the
     * PL_DPF_RESIZE_LOG environment variable is unset). */
    DpfX11ResizeHelper resizeHelper_;

    DISTRHO_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PitchLabDpfUI)
};

END_NAMESPACE_DISTRHO

#endif /* PL_DPF_UI_HPP_INCLUDED */
