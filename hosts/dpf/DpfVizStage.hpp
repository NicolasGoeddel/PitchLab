/*
 * PitchLab - DPF Lab UI visualization stage (Package I, Step 2).
 *
 * Four real-time tabs, all drawn with ImDrawList (Waterfall additionally uses
 * a GL texture). Reuses pl_rfft from the C11 core; no external FFT library.
 */
#ifndef PL_DPF_VIZ_STAGE_HPP_INCLUDED
#define PL_DPF_VIZ_STAGE_HPP_INCLUDED

#include <cstdint>
#include <vector>

#include "imgui.h"

#include "pl_instance.h"

class DpfTelemetryBridge;
struct PL_Formant;

namespace pldpf {

/* Interface implemented by PitchLabDpfUI: parameter access and preview
 * keyboard injection without exposing the DPF plugin class here. */
struct DpfVizHost
{
    virtual ~DpfVizHost() = default;

    virtual const DpfTelemetryBridge* vizTelemetry() const = 0;
    /* WP-120: injectable clock for deterministic offline-bounce tests.
     * Default implementation returns the shared steady clock (DpfVizStage.cpp). */
    virtual int64_t vizNowNs() const;
    virtual double vizSampleRate() const = 0;
    virtual float  vizParam(int index) const = 0;
    virtual void   vizSetParam(int index, float value) = 0;
    virtual void   vizBeginEdit(int index) = 0;
    virtual void   vizEndEdit(int index) = 0;
    virtual void   vizPreviewNote(int note, bool on) = 0;
};

class DpfVizStage
{
public:
    enum Tab
    {
        TabPitch = 0,
        TabSpectrum,
        TabWaterfall,
        TabXray,
        TabCount
    };

    DpfVizStage();
    ~DpfVizStage();

    /* Audit E / P1.8c: delete the waterfall GL texture while the GL context
     * is still current (called from the UI destructor before ImGui shutdown). */
    void releaseGlResources();

    void draw(DpfVizHost& host, ImVec2 pos, ImVec2 size, float dt);

    int  tab() const { return tab_; }
    void setTab(int t);

    /* WP-91: Pitch Min/Max overlay geometry. Pure function so the headless
     * test can verify clamping, monotonicity and parameter tracking without a
     * GL context. `minFrac`/`maxFrac` are log-frequency positions 0..1 over
     * the spectrum x-axis (kFMin..kFMax); `minMidi`/`maxMidi` are fractional
     * MIDI notes at the given A4 reference. A4 <= 0 falls back to 440 Hz. */
    struct PitchBounds
    {
        bool  valid;
        float minHz;
        float maxHz;
        float minMidi;
        float maxMidi;
        float minFrac;
        float maxFrac;
    };
    static PitchBounds computePitchBounds(float minHz, float maxHz, float a4);

    /* WP-109: Piano-Roll vertical zoom - five discrete octave steps plus the
     * live Auto-Fit mode. Pure UI state: no DSP effect, no host parameter. */
    enum PitchZoomMode
    {
        PitchZoomFit = 0,
        PitchZoom1Oct,
        PitchZoom2Oct,
        PitchZoom3Oct,
        PitchZoom4Oct,
        PitchZoomFull,
        PitchZoomCount
    };

    static constexpr float kPitchFullLo   = 24.0f;   /* C1 */
    static constexpr float kPitchFullHi   = 108.0f;  /* C8 */
    static constexpr float kPitchFullSpan = kPitchFullHi - kPitchFullLo; /* 84 */

    int  pitchZoomMode() const { return pitchZoomMode_; }
    void setPitchZoomMode(int mode);

    static float pitchZoomSpanSemis(int mode);
    static int   nearestPitchZoomStep(float spanSemis);

    /* WP-109: pure Auto-Fit geometry. `hasData` is false while the visible
     * history holds no enabled layer note; the viewport then keeps its centre
     * and is only clamped into [minSpan, maxSpan]. */
    struct PitchFitTarget
    {
        bool  valid;
        float loMidi;
        float hiMidi;
        float minSpan;
        float maxSpan;
    };
    static PitchFitTarget computePitchFitTarget(bool hasData,
                                                float dataMinMidi,
                                                float dataMaxMidi,
                                                bool hasLiveData,
                                                float liveCenterMidi,
                                                float timelineHeightPx,
                                                float currentLo,
                                                float currentHi);

    /* WP-109: asymmetric per-edge damping (fast expansion, slow contraction
     * with an inward deadband). Writes the new viewport bounds in place. */
    static void stepPitchFitViewport(float targetLo, float targetHi,
                                     float minSpan, float maxSpan,
                                     float dt,
                                     float* ioLo, float* ioHi);

private:
    struct PitchSample
    {
        float inF0;
        float confidence;
        int   voiced;
        float refF0;
        int   refActive;
        /* WP-114d: eingefrorene Quell-f0 fuer die eigene Frost-Linie. */
        float freezeF0;
        uint8_t freezeActive;
        float voiceMidi[16];
        /* Paket I.4: rohe gespielte MIDI-Note je Stimme (-1 = leer) und der
         * tatsaechliche kontinuierliche Ausgangs-Pitch in Frakton-MIDI
         * (inkl. Glide/Pitch-Wheel/Per-Stimme-Vibrato, -1 = keine Stimme). */
        int8_t midiNote[16];
        float  voiceOutMidi[16];
        int   voiceActive;
        int   percHit;
    };

    static constexpr int kHistoryCapacity = 420;
    static constexpr int kFftSize = 2048;
    static constexpr int kBins = kFftSize / 2 + 1;
    static constexpr int kWfW = 256;
    static constexpr int kWfH = 128;

    void drawStageHeader(DpfVizHost& host, ImVec2 pos, ImVec2 size);
    void drawPitch(DpfVizHost& host, ImVec2 pos, ImVec2 size, const PL_UiState& ui);
    void drawSpectrum(DpfVizHost& host, ImVec2 pos, ImVec2 size, const PL_UiState& ui);
    void drawWaterfall(DpfVizHost& host, ImVec2 pos, ImVec2 size, const PL_UiState& ui);
    void drawXray(DpfVizHost& host, ImVec2 pos, ImVec2 size, const PL_UiState& ui);

    /* WP-109: discretely step the vertical zoom around a normalized anchor
     * (0 = lowest visible pitch, 1 = highest), and turn Fit off on manual
     * navigation input. */
    void stepPitchZoom(int dir, float anchorNorm01);
    void disengagePitchFit();
    void syncPitchScrollFromView();
    void applyPitchScrollToView();

    void pushHistory(const PL_UiState& ui, float percRms, float a4);
    void ensureFft();
    void computeSpectra(DpfVizHost& host, const PL_UiState& ui);
    void ensureCepFormant(double sr);
    void cancelSplitDrag(DpfVizHost& host);
    void computeLpcEnvelopeDb(const float* k, int order, double sr,
                              float mixEff, float deemphWeight,
                              float* outBinsDb);
    void rebuildTables(double sr);
    void decayToFloor(float alpha);
    bool allAtFloor() const;
    bool envelopeVisible(const float* db) const;
    void ensureWaterfallTexture();
    void uploadWaterfallColumn(DpfVizHost& host, int source);
    ImU32 waterfallColor(float db01) const;

    int    tab_ = TabSpectrum;
    int    binsMode_ = 1;      /* 0 Off, 1 Collisions, 2 All Bins */
    int    wfSource_ = 0;      /* 0 Output, 1 Input 1, 2 Harm/Perc (Diff) */
    bool   showIn_ = true;
    bool   showOut_ = true;
    bool   showSrcK_ = true;
    bool   showNnK_ = true;
    /* Paket I.4: Layer-Toggles im Pitch & Piano Header. */
    bool   showPitchIn1_ = true;
    bool   showPitchIn2_ = true;
    bool   showPitchMidi_ = true;
    bool   showPitchVoices_ = true;

    PitchSample hist_[kHistoryCapacity] = {};
    int  histWrite_ = 0;
    int  histCount_ = 0;
    float sampleAccum_ = 0.0f;
    float lastPercRms_ = 0.0f;

    /* FFT / spectrum buffers (UI thread only). */
    void*  rfft_ = nullptr;
    float  window_[kFftSize] = {};
    float  fftIn_[kFftSize] = {};
    float  fftOut_[kFftSize] = {};
    float  specInDb_[kBins] = {};
    float  specOutDb_[kBins] = {};

    /* Smoothed display data (framerate independent 1-pole, ~100 ms). */
    float  specInSm_[kBins] = {};
    float  specOutSm_[kBins] = {};
    float  envSrcRawDb_[kBins] = {};
    float  envSrcSm_[kBins] = {};
    /* WP-101: effektive angewandte Formant-Huelle (violette Target-Kurve) und
     * der Multi-Voice-Formant-Korridor (untere/obere Kante). Rein UI-Thread. */
    float  envTargetRawDb_[kBins] = {};
    float  envTargetSm_[kBins] = {};
    float  envBandLoRawDb_[kBins] = {};
    float  envBandHiRawDb_[kBins] = {};
    float  envBandLoSm_[kBins] = {};
    float  envBandHiSm_[kBins] = {};
    bool   haveSpectrum_ = false;
    bool   specSmoothInit_ = false;
    bool   envSmoothInit_ = false;
    bool   targetSmInit_ = false;
    bool   bandSmActive_ = false;
    bool   nnActive_ = false;

    /* Precomputed tables (rebuilt only when the sample rate changes). */
    float  deemphDb_[kBins] = {};
    float  specCurveBin0_[281] = {};
    float  specCurveBin1_[281] = {};
    float  specCurveFrac_[281] = {};
    int    wfBin_[kWfH] = {};
    int    xrayBandBin0_[40] = {};
    int    xrayBandBin1_[40] = {};
    double tableSr_ = -1.0;
    double deemphSr_ = -1.0;

    /* New-audio dirty tracking + silence decay. */
    uint32_t lastSpecWritePos_ = 0;
    uint32_t lastWfWritePos_ = 0;
    double lastAudioTime_ = 0.0;
    double lastWfColumnTime_ = 0.0;
    bool   curvesAtFloor_ = false;
    float  lastDt_ = 1.0f / 60.0f;

    /* Waterfall GL texture. */
    uint32_t tex_ = 0;
    int      texWrite_ = 0;
    bool     texFailed_ = false;
    unsigned char column_[kWfH * 3] = {};

    /* Preview keyboard state. */
    int  previewHeldNote_ = -1;

    /* WP-109: vertical pitch viewport in fractional MIDI notes. The piano
     * keyboard and the timeline share these continuous bounds; pitchScroll_
     * (0 = C1, 1 = C8) mirrors them for the scrollbar. */
    int   pitchZoomMode_       = PitchZoomFit;
    float pitchViewLo_         = 48.0f;  /* C3 initial startup viewport */
    float pitchViewHi_         = 72.0f;  /* C5 initial startup viewport */
    bool  pitchFitInitialized_ = false;
    float pitchScroll_         = 0.40f;  /* synchronized with pitchViewLo_ */
    /* Paket I.4b/WP-109: 1:1 drag-to-scroll directly on the Piano-Roll
     * timeline. The start edge is stored in semitones so the drag stays exact
     * right after a Fit -> fixed-step switch. */
    float pitchDragStartY_     = 0.0f;
    float pitchDragStartLo_    = 48.0f;

    /* Spectrum split drag. */
    bool splitDragging_ = false;

    /* WP-120: true while an offline bounce pauses the heavy 60 Hz analyzers. */
    bool offlinePaused_ = false;

    /* WP-89: UI-thread cepstrum formant envelope for the Phase Vocoder. The
     * DSP engine uses pl_formant (not LPC) on the vocoder motor, so the
     * analyzer runs the same estimator on the already-available FFT frame.
     * Strictly UI-thread, zero audio CPU. */
    PL_Formant* cepFormant_ = nullptr;
    double      cepFormantSr_ = -1.0;
    int         lastEnvMotor_ = -1;

#if defined(PL_DPF_TEST_HOOKS) && PL_DPF_TEST_HOOKS
public:
    /* Headless test inspection hooks (no effect in the shipped build). */
    bool   testIsSplitDragging() const { return splitDragging_; }
    int testHistCount() const { return histCount_; }
    bool   testSrcEnvelopeVisible() const { return envelopeVisible(envSrcSm_); }
    bool   testNnEnvelopeVisible() const
    {
        return nnActive_ && targetSmInit_ && envelopeVisible(envTargetSm_);
    }
    const float* testEnvSrcSm() const { return envSrcSm_; }
    const float* testSpecInSm() const { return specInSm_; }
    /* WP-101: Target-Kurve und Formant-Korridor (nur Test). */
    bool   testTargetEnvelopeVisible() const
    {
        return targetSmInit_ && envelopeVisible(envTargetSm_);
    }
    const float* testEnvTargetSm() const { return envTargetSm_; }
    bool   testSpreadBandVisible() const
    {
        return bandSmActive_ && envelopeVisible(envBandHiSm_);
    }
    const float* testEnvBandLoSm() const { return envBandLoSm_; }
    const float* testEnvBandHiSm() const { return envBandHiSm_; }
    static constexpr int testFftSize() { return kFftSize; }
    static constexpr int testBins() { return kBins; }
    /* WP-109: Piano-Roll zoom inspection / injection hooks. */
    float testPitchViewLo() const { return pitchViewLo_; }
    float testPitchViewHi() const { return pitchViewHi_; }
    bool  testPitchFitInitialized() const { return pitchFitInitialized_; }
    void  testSetPitchLayers(bool in1, bool in2, bool midi, bool voices)
    {
        showPitchIn1_ = in1;
        showPitchIn2_ = in2;
        showPitchMidi_ = midi;
        showPitchVoices_ = voices;
    }
    void  testPushPitchSample(float inF0, bool voiced,
                              float refF0, bool refActive,
                              int midiNote0, float voiceOutMidi0,
                              float a4 = 440.0f);
    /* WP-114d: drive pushHistory() from a synthetic PL_UiState and inspect the
     * newest stored sample (Piano-Roll freeze fallback). */
    void  testPushHistoryFromUi(const PL_UiState& ui, float a4 = 440.0f);
    float testLastVoiceOutMidi(int v) const;
    float testLastFreezeF0() const;
    int   testLastFreezeActive() const;
#endif
};

} // namespace pldpf

#endif /* PL_DPF_VIZ_STAGE_HPP_INCLUDED */
