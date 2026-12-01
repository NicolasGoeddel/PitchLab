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

namespace pldpf {

/* Interface implemented by PitchLabDpfUI: parameter access and preview
 * keyboard injection without exposing the DPF plugin class here. */
struct DpfVizHost
{
    virtual ~DpfVizHost() = default;

    virtual const DpfTelemetryBridge* vizTelemetry() const = 0;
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

    void draw(DpfVizHost& host, ImVec2 pos, ImVec2 size, float dt);

    int  tab() const { return tab_; }
    void setTab(int t);

private:
    struct PitchSample
    {
        float inF0;
        float confidence;
        int   voiced;
        float refF0;
        int   refActive;
        float voiceMidi[16];
        int   voiceActive;
        int   percHit;
    };

    static constexpr int kHistoryCapacity = 420;
    static constexpr int kFftSize = 2048;
    static constexpr int kWfW = 256;
    static constexpr int kWfH = 128;

    void drawStageHeader(DpfVizHost& host, ImVec2 pos, ImVec2 size);
    void drawPitch(DpfVizHost& host, ImVec2 pos, ImVec2 size, const PL_UiState& ui);
    void drawSpectrum(DpfVizHost& host, ImVec2 pos, ImVec2 size, const PL_UiState& ui);
    void drawWaterfall(DpfVizHost& host, ImVec2 pos, ImVec2 size, const PL_UiState& ui);
    void drawXray(DpfVizHost& host, ImVec2 pos, ImVec2 size, const PL_UiState& ui);

    void pushHistory(const PL_UiState& ui, float percRms);
    void ensureFft();
    void computeSpectra(DpfVizHost& host, const PL_UiState& ui);
    void ensureWaterfallTexture();
    void uploadWaterfallColumn(DpfVizHost& host, int source);
    ImU32 waterfallColor(float db01) const;

    int    tab_ = TabSpectrum;
    int    binsMode_ = 1;      /* 0 Aus, 1 Kollisionen, 2 Alle Bins */
    int    wfSource_ = 0;      /* 0 Output, 1 Input 1, 2 Harm/Perc (Diff) */
    bool   showIn_ = true;
    bool   showOut_ = true;
    bool   showSrcK_ = true;
    bool   showNnK_ = true;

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
    float  specInDb_[kFftSize / 2 + 1] = {};
    float  specOutDb_[kFftSize / 2 + 1] = {};
    bool   haveSpectrum_ = false;

    /* Waterfall GL texture. */
    uint32_t tex_ = 0;
    int      texWrite_ = 0;
    bool     texFailed_ = false;
    unsigned char column_[kWfH * 3] = {};

    /* Preview keyboard state. */
    int  previewHeldNote_ = -1;

    /* Vertical pitch-axis scroll (0 = C1, 1 = C7). */
    float pitchScroll_ = 0.6667f;

    /* Spectrum split drag. */
    bool splitDragging_ = false;
};

} // namespace pldpf

#endif /* PL_DPF_VIZ_STAGE_HPP_INCLUDED */
