/*
 * PitchLab - DPF Lab UI visualization stage implementation.
 *
 * Audit E / P1.8c: lifecycle, analyzer/FFT/LPC math, stage header and
 * public draw dispatch. Tab renderers live in DpfVizPitch.cpp,
 * DpfVizSpectrum.cpp, DpfVizWaterfall.cpp and DpfVizXray.cpp.
 */
#include "DpfVizStage.hpp"
#include "DpfVizStageInternal.hpp"

#include "DpfTelemetryBridge.hpp"
#include "DpfUiStyle.hpp"
#include "pl_chord_detect.h"
#include "pl_fft.h"
#include "pl_formant.h"
#include "pl_lpc.h"
#include "pl_params.h"
#include "pl_humanize.h"
#include "pl_voice_char.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace pldpf {

int64_t DpfVizHost::vizNowNs() const
{
    return DpfTelemetryBridge::steadyNowNs();
}

using namespace viz_detail;

#if defined(PL_DPF_TEST_HOOKS) && PL_DPF_TEST_HOOKS
/* WP-109: push one synthetic Pitch-Roll history sample from a headless test.
 * Bypasses the audio ring so pure geometry checks need no PL_Instance. */
void DpfVizStage::testPushPitchSample(float inF0, bool voiced, float refF0,
                                      bool refActive, int midiNote0,
                                      float voiceOutMidi0, float a4)
{
    (void)a4;
    PitchSample s {};
    s.inF0 = inF0;
    s.confidence = 1.0f;
    s.voiced = voiced ? 1 : 0;
    s.refF0 = refF0;
    s.refActive = refActive ? 1 : 0;
    s.freezeF0 = 0.0f;
    s.freezeActive = 0u;
    for (int v = 0; v < 16; ++v)
    {
        s.voiceMidi[v] = -1.0f;
        s.midiNote[v] = -1;
        s.voiceOutMidi[v] = -1.0f;
    }
    if (midiNote0 >= 0)
        s.midiNote[0] = static_cast<int8_t>(midiNote0);
    s.voiceOutMidi[0] = voiceOutMidi0;
    s.percHit = 0;
    hist_[histWrite_] = s;
    histWrite_ = (histWrite_ + 1) % kHistoryCapacity;
    if (histCount_ < kHistoryCapacity)
        ++histCount_;
}

/* WP-114d: exercise the real pushHistory() fallback from a synthetic UI
 * snapshot (frozen source while the live mic is silent). */
void DpfVizStage::testPushHistoryFromUi(const PL_UiState& ui, float a4)
{
    pushHistory(ui, 0.0f, a4);
}

float DpfVizStage::testLastVoiceOutMidi(int v) const
{
    if (histCount_ <= 0 || v < 0 || v >= 16)
        return -1.0f;
    const PitchSample& s =
        hist_[(histWrite_ - 1 + kHistoryCapacity) % kHistoryCapacity];
    return s.voiceOutMidi[v];
}

float DpfVizStage::testLastFreezeF0() const
{
    if (histCount_ <= 0)
        return 0.0f;
    const PitchSample& s =
        hist_[(histWrite_ - 1 + kHistoryCapacity) % kHistoryCapacity];
    return s.freezeActive ? s.freezeF0 : 0.0f;
}

int DpfVizStage::testLastFreezeActive() const
{
    if (histCount_ <= 0)
        return 0;
    const PitchSample& s =
        hist_[(histWrite_ - 1 + kHistoryCapacity) % kHistoryCapacity];
    return static_cast<int>(s.freezeActive);
}
#endif

DpfVizStage::DpfVizStage()
{
    for (int b = 0; b < kBins; ++b)
    {
        specInDb_[b] = kDbMin;
        specOutDb_[b] = kDbMin;
        specInSm_[b] = kDbMin;
        specOutSm_[b] = kDbMin;
        envSrcRawDb_[b] = kDbMin;
        envSrcSm_[b] = kDbMin;
        envTargetRawDb_[b] = kDbMin;
        envTargetSm_[b] = kDbMin;
        envBandLoRawDb_[b] = kDbMin;
        envBandHiRawDb_[b] = kDbMin;
        envBandLoSm_[b] = kDbMin;
        envBandHiSm_[b] = kDbMin;
    }
}

DpfVizStage::~DpfVizStage()
{
    if (rfft_ != nullptr)
        pl_rfft_destroy(&rfft_);
    if (cepFormant_ != nullptr)
        pl_formant_destroy(&cepFormant_);
    /* The GL context may already be gone when the UI object is destroyed;
     * leaking one small texture is safer than calling GL without a context. */
    tex_ = 0;
}

void DpfVizStage::setTab(int t)
{
    if (t < 0) t = 0;
    if (t >= TabCount) t = TabCount - 1;
    tab_ = t;
}

/* WP-89: release an open split-line host edit exactly once. Used both when
 * the drag ends normally and when the line disappears (motor or tab change)
 * mid-drag, so vizBeginEdit/vizEndEdit stay strictly paired. */
void DpfVizStage::cancelSplitDrag(DpfVizHost& host)
{
    if (splitDragging_)
    {
        splitDragging_ = false;
        host.vizEndEdit(PL_PARAM_MULTIRES_SPLIT_HZ);
    }
}

/* WP-89: lazy UI-thread cepstrum estimator for the Phase Vocoder motor. */
void DpfVizStage::ensureCepFormant(double sr)
{
    if (cepFormant_ == nullptr)
    {
        cepFormant_ = pl_formant_create(kFftSize, 1);
        cepFormantSr_ = -1.0;
    }
    if (cepFormant_ != nullptr && sr != cepFormantSr_)
    {
        pl_formant_set_sample_rate(cepFormant_, static_cast<float>(sr));
        cepFormantSr_ = sr;
    }
}

void DpfVizStage::pushHistory(const PL_UiState& ui, float, float a4)
{
    PitchSample s {};
    s.inF0 = ui.f0;
    s.confidence = ui.confidence;
    s.voiced = ui.voiced;
    s.refF0 = ui.refF0;
    s.refActive = ui.refActive;
    s.voiceActive = ui.activeVoices;
    /* WP-114d: with Freeze active the motor runs the frozen loop, so every
     * audible voice is anchored to the captured source pitch even when the
     * live mic is silent or singing a different note (Live Input follow). */
    const bool frozenSource = (ui.freezeState == PL_FREEZE_STATE_FROZEN
                               && ui.freezeCapturedF0 > 20.0f);
    const double srcF0 = frozenSource
        ? static_cast<double>(ui.freezeCapturedF0)
        : static_cast<double>(ui.f0);
    const bool srcVoiced = frozenSource
        || (ui.voiced != 0 && ui.f0 > 0.0f);
    s.freezeF0 = frozenSource ? ui.freezeCapturedF0 : 0.0f;
    s.freezeActive = frozenSource ? 1u : 0u;
    const double a4d = (a4 > 0.0f) ? static_cast<double>(a4) : 440.0;
    for (int v = 0; v < 16; ++v)
    {
        s.voiceMidi[v] = -1.0f;
        s.midiNote[v] = -1;
        s.voiceOutMidi[v] = -1.0f;
        if (ui.voiceState[v] != 0 && ui.voiceNote[v] >= 0)
        {
            s.voiceMidi[v] = static_cast<float>(ui.voiceNote[v]);
            s.midiNote[v] = static_cast<int8_t>(ui.voiceNote[v]);
        }
        /* Paket I.4: true continuous output pitch, including glide, pitch
         * wheel and per-voice vibrato. WP-114d: anchored to the frozen source
         * when Freeze is active. */
        if (srcVoiced && srcF0 > 0.0 && ui.voiceFactor[v] > 0.0f
            && ui.voiceState[v] != PL_VOICE_IDLE
            && ui.voiceState[v] != PL_VOICE_PRIMING)
            s.voiceOutMidi[v] = static_cast<float>(hzToMidi(
                srcF0 * static_cast<double>(ui.voiceFactor[v]), a4d));
    }

    const Theme& t = theme();
    (void)t;
    s.percHit = 0;
    hist_[histWrite_] = s;
    histWrite_ = (histWrite_ + 1) % kHistoryCapacity;
    if (histCount_ < kHistoryCapacity)
        ++histCount_;
}

void DpfVizStage::ensureFft()
{
    if (rfft_ != nullptr)
        return;
    if (pl_rfft_create(&rfft_, kFftSize) != 1)
    {
        rfft_ = nullptr;
        return;
    }
    for (int i = 0; i < kFftSize; ++i)
        window_[i] = 0.5f - 0.5f * std::cos(2.0f * kPi * static_cast<float>(i)
                                           / static_cast<float>(kFftSize - 1));
}

void DpfVizStage::rebuildTables(double sr)
{
    if (sr != tableSr_)
    {
        const double ratio = static_cast<double>(kFMax / kFMin);
        for (int i = 0; i <= 280; ++i)
        {
            const float t = static_cast<float>(i) / 280.0f;
            const float f = kFMin * static_cast<float>(std::pow(ratio, t));
            const float binF = f * static_cast<float>(kFftSize)
                             / static_cast<float>(sr);
            int b0 = static_cast<int>(binF);
            b0 = (b0 < 0) ? 0 : ((b0 >= kBins) ? kBins - 1 : b0);
            const int b1 = std::min(b0 + 1, kBins - 1);
            specCurveBin0_[i] = static_cast<float>(b0);
            specCurveBin1_[i] = static_cast<float>(b1);
            specCurveFrac_[i] = std::max(0.0f, binF - static_cast<float>(b0));
        }

        for (int y = 0; y < kWfH; ++y)
        {
            const float t = static_cast<float>(y) / static_cast<float>(kWfH - 1);
            const float f = kFMin * static_cast<float>(std::pow(ratio, t));
            int b0 = static_cast<int>(f * static_cast<float>(kFftSize)
                                      / static_cast<float>(sr));
            b0 = (b0 < 0) ? 0 : ((b0 >= kBins) ? kBins - 1 : b0);
            wfBin_[y] = b0;
        }

        for (int b = 0; b < 40; ++b)
        {
            const float f0 = 40.0f * std::pow(400.0f,
                static_cast<float>(b) / 40.0f);
            const float f1 = 40.0f * std::pow(400.0f,
                static_cast<float>(b + 1) / 40.0f);
            int bin0 = static_cast<int>(f0 * static_cast<float>(kFftSize)
                                        / static_cast<float>(sr));
            int bin1 = static_cast<int>(f1 * static_cast<float>(kFftSize)
                                        / static_cast<float>(sr));
            bin0 = (bin0 < 0) ? 0 : ((bin0 >= kBins) ? kBins - 1 : bin0);
            bin1 = (bin1 < bin0) ? bin0 : ((bin1 >= kBins) ? kBins - 1 : bin1);
            xrayBandBin0_[b] = bin0;
            xrayBandBin1_[b] = bin1;
        }
        tableSr_ = sr;
    }

    if (sr != deemphSr_)
    {
        const float pre = static_cast<float>(pl_lpc_preemphasis_alpha(sr));
        for (int b = 0; b < kBins; ++b)
        {
            const float w = kPi * 2.0f * static_cast<float>(b)
                          / static_cast<float>(kFftSize);
            const float re = 1.0f - pre * std::cos(w);
            const float im = pre * std::sin(w);
            const float dm = std::max(std::sqrt(re * re + im * im), 1.0e-6f);
            deemphDb_[b] = 20.0f * std::log10(dm);
        }
        deemphSr_ = sr;
    }
}

void DpfVizStage::computeLpcEnvelopeDb(const float* k, int order, double sr,
                                       float mixEff, float deemphWeight,
                                       float* outBinsDb)
{
    if (k == nullptr || outBinsDb == nullptr || sr <= 0.0)
        return;
    order = (order < 1) ? 1 : ((order > 64) ? 64 : order);

    /* Step-up: Reflexions- -> Direktform A(z) = 1 - sum a_j z^-j
     * (same convention as src/gui/SpectrumAnalyzer.cpp and lpc_from_reflection). */
    float cur[65] = {};
    float nxt[65] = {};
    cur[0] = 1.0f;
    for (int i = 1; i <= order; ++i)
    {
        for (int j = 0; j <= order; ++j)
            nxt[j] = cur[j];
        nxt[i] = k[i - 1];
        for (int j = 1; j < i; ++j)
            nxt[j] = cur[j] - k[i - 1] * cur[i - j];
        std::memcpy(cur, nxt, sizeof(float) * static_cast<size_t>(order + 1));
    }

    /* WP-101: pole damping with the same mix curve as the audio path. */
    float work[kFftSize] = {};
    work[0] = 1.0f;
    {
        float gk = mixEff;
        for (int i = 1; i <= order; ++i)
        {
            work[i] = -cur[i] * gk;
            gk *= mixEff;
        }
    }

    float_complex spec[kBins];
    pl_rfft_forward(rfft_, work, spec);

    for (int b = 0; b < kBins; ++b)
    {
        const float mag = std::max(std::abs(spec[b]), 1.0e-12f);
        const float db = -20.0f * std::log10(mag) - deemphWeight * deemphDb_[b];
        outBinsDb[b] = clampf(db, -120.0f, 60.0f);
    }
}

void DpfVizStage::decayToFloor(float alpha)
{
    for (int b = 0; b < kBins; ++b)
    {
        specInSm_[b] += (kDbMin - specInSm_[b]) * alpha;
        specOutSm_[b] += (kDbMin - specOutSm_[b]) * alpha;
        envSrcSm_[b] += (kDbMin - envSrcSm_[b]) * alpha;
        envTargetSm_[b] += (kDbMin - envTargetSm_[b]) * alpha;
        envBandLoSm_[b] += (kDbMin - envBandLoSm_[b]) * alpha;
        envBandHiSm_[b] += (kDbMin - envBandHiSm_[b]) * alpha;
    }
    bandSmActive_ = false;
}

/* WP-81g: a formant envelope that has decayed to the floor must not be drawn
 * as a flat line glued to the bottom border. */
bool DpfVizStage::envelopeVisible(const float* db) const
{
    for (int b = 0; b < kBins; ++b)
        if (db[b] > kDbMin + 0.5f)
            return true;
    return false;
}

bool DpfVizStage::allAtFloor() const
{
    for (int b = 0; b < kBins; ++b)
    {
        if (std::fabs(specInSm_[b] - kDbMin) > 0.1f
            || std::fabs(specOutSm_[b] - kDbMin) > 0.1f
            || std::fabs(envSrcSm_[b] - kDbMin) > 0.1f
            || std::fabs(envTargetSm_[b] - kDbMin) > 0.1f)
            return false;
    }
    return true;
}

void DpfVizStage::computeSpectra(DpfVizHost& host, const PL_UiState& ui)
{
    /* WP-120: freeze the last rendered curves during an offline bounce:
     * zero copyRecent(), zero FFT, zero formant estimation. */
    if (offlinePaused_) return;

    ensureFft();
    if (rfft_ == nullptr)
        return;

    const DpfTelemetryBridge* tel = host.vizTelemetry();
    if (tel == nullptr)
        return;

    const double sr = std::max(8000.0, host.vizSampleRate());
    rebuildTables(sr);

    const uint64_t wp = tel->writePosition();
    const double now = stageNow();
    const float dt = clampf(lastDt_, 0.001f, 0.25f);
    const float alpha = 1.0f - std::exp(-dt / 0.10f);

    if (wp != lastSpecWritePos_)
    {
        lastSpecWritePos_ = wp;
        lastAudioTime_ = now;
        curvesAtFloor_ = false;

        std::memset(fftIn_, 0, sizeof(fftIn_));
        std::memset(fftOut_, 0, sizeof(fftOut_));
        if (tel->copyRecent(fftIn_, fftOut_, kFftSize, 8192u) == 0)
            return;  /* ring not primed yet */

        float_complex specIn[kBins];
        float_complex specOut[kBins];
        for (int i = 0; i < kFftSize; ++i)
        {
            fftIn_[i] *= window_[i];
            fftOut_[i] *= window_[i];
        }
        pl_rfft_forward(rfft_, fftIn_, specIn);
        pl_rfft_forward(rfft_, fftOut_, specOut);

        const float norm = static_cast<float>(kFftSize) * 0.25f;
        float magIn[kBins];
        float magInMax = 0.0f;
        for (int b = 0; b < kBins; ++b)
        {
            const float mIn = std::abs(specIn[b]);
            magIn[b] = mIn;
            if (mIn > magInMax)
                magInMax = mIn;
            specInDb_[b] = static_cast<float>(20.0 * std::log10(
                std::max(mIn / norm, 1e-6f)));
            specOutDb_[b] = static_cast<float>(20.0 * std::log10(
                std::max(std::abs(specOut[b]) / norm, 1e-6f)));
        }
        haveSpectrum_ = true;

        if (!specSmoothInit_)
        {
            std::memcpy(specInSm_, specInDb_, sizeof(specInSm_));
            std::memcpy(specOutSm_, specOutDb_, sizeof(specOutSm_));
            specSmoothInit_ = true;
        }
        else
        {
            for (int b = 0; b < kBins; ++b)
            {
                specInSm_[b] += (specInDb_[b] - specInSm_[b]) * alpha;
                specOutSm_[b] += (specOutDb_[b] - specOutSm_[b]) * alpha;
            }
        }

        /* WP-89: the formant analyzer follows the active engine. The Phase
         * Vocoder uses pl_formant (cepstrum), all other motors use LPC. A
         * vocoder <-> non-vocoder switch invalidates the smoothers so the
         * old curve never lingers. */
        const int motor = static_cast<int>(
            host.vizParam(PL_PARAM_ENGINE_MOTOR) + 0.5f);
        const bool isVocoder = (motor == 0);
        if (lastEnvMotor_ >= 0 && ((lastEnvMotor_ == 0) != isVocoder))
        {
            envSmoothInit_ = false;
            targetSmInit_ = false;
            bandSmActive_ = false;
        }
        lastEnvMotor_ = motor;

        /* Formant envelopes: only on the spectrum tab, only with a formant
         * mode that produces a curve, and only while a voice is actually
         * active. WP-81g: in silence or on unvoiced noise the frozen last
         * vowel shape used to be re-calibrated against the live noise floor
         * and floated up and down; the curves now fade out instead. WP-89:
         * requiring activeVoices > 0 also stops Src/NN floating as a ghost
         * after all MIDI keys are released while the mic keeps singing. */
        bool envValid = false;
        bool targetValid = false;
        bool nnValid = false;
        bool corridorThisFrame = false;
        nnActive_ = false;
        /* WP-114d: frozen loop keeps voices, spectrum curves and markers
         * active even with a silent live mic (Pitch Follow = Live Input). */
        const bool frozenSource = (ui.freezeState == PL_FREEZE_STATE_FROZEN
                                   && ui.freezeCapturedF0 > 20.0f);
        const bool voiceActive = (frozenSource
                                  || (ui.voiced != 0 && ui.f0 > 0.0f))
                              && (ui.activeVoices > 0);
        const float effSrcF0 = frozenSource
            ? ui.freezeCapturedF0
            : ((ui.voiced != 0 && ui.f0 > 0.0f) ? ui.f0 : 0.0f);
        if (tab_ == TabSpectrum)
        {
            const int fmode = static_cast<int>(
                host.vizParam(PL_PARAM_FORMANT_MODE) + 0.5f);
            const int fmodel = static_cast<int>(
                host.vizParam(PL_PARAM_FORMANT_MODEL) + 0.5f);
            const float mix = clampf(host.vizParam(PL_PARAM_FORMANT_MIX) * 0.01f,
                                     0.0f, 1.0f);
            const float shift = clampf(host.vizParam(PL_PARAM_FORMANT_SHIFT) * 0.01f,
                                       0.0f, 1.0f);
            const float humAmt = clampf(
                host.vizParam(PL_PARAM_HUMANIZE_AMOUNT) * 0.01f, 0.0f, 1.0f);
            const float vcAmt = clampf(
                host.vizParam(PL_PARAM_VOICE_CHARACTER) * 0.01f, 0.0f, 1.0f);
            const float effVc = humAmt * vcAmt;
            const float humSpreadPct = clampf(
                host.vizParam(PL_PARAM_HUMANIZE_FORMANT_SPREAD), 0.0f, 50.0f);
            /* WP-81f / WP-103: The violet NN-k64 curve only exists for
             * "Formant = Preserve" with an NN model (excluding Classic LPC
             * at 0 and Cepstrum LPC at the last choice index). */
            const PL_ParamDesc* fmDesc = pl_params_at(PL_PARAM_FORMANT_MODEL);
            const int cepsIdx = (fmDesc != nullptr && fmDesc->nChoices > 1)
                                    ? (fmDesc->nChoices - 1) : -1;
            const bool nnCurveAllowed = !isVocoder
                                      && (fmode == 1 && fmodel > 0
                                          && fmodel != cepsIdx);
            const float fallbackFactor = (ui.effectiveFactor > 0.0f)
                ? ui.effectiveFactor : 1.0f;
            float centerA = 1.0f;
            float minA = 1.0f;
            float maxA = 1.0f;
            float baseTgt[kBins];

            computeVoiceWarpRange(ui, fmode, shift, humAmt, humSpreadPct,
                                  fallbackFactor, &centerA, &minA, &maxA);
            const bool corridorWanted = (fmode == 1) && (mix > 0.01f)
                                     && ((maxA - minA) > 0.005f);

            if (isVocoder)
            {
                /* Phase Vocoder: the engine runs the cepstrum formant stage,
                 * not LPC. Estimate the same envelope on the UI thread from
                 * the already-computed input frame (zero audio CPU). */
                const bool cepActive = (fmode != 0)
                                     && (showSrcK_ || showNnK_)
                                     && (ui.activeVoices > 0)
                                     && (magInMax / norm > 1.0e-4f);
                if (cepActive)
                {
                    ensureCepFormant(sr);
                    if (cepFormant_ != nullptr)
                    {
                        /* WP-90b: keep the drawn cepstrum envelope 1:1 in
                         * step with the DSP engine on high vocals. */
                        pl_formant_set_f0(cepFormant_, effSrcF0);
                        pl_formant_estimate(cepFormant_, 0, magIn);
                        const float* env = pl_formant_envelope(cepFormant_, 0);
                        if (env != nullptr)
                        {
                            for (int b = 0; b < kBins; ++b)
                            {
                                const float db = static_cast<float>(
                                    20.0 * std::log10(
                                        std::max(env[b] / norm, 1e-6f)));
                                envSrcRawDb_[b] = clampf(db, kDbMin, kDbMax);
                            }
                            envValid = true;

                            /* WP-101: violet Target curve = effective applied
                             * cepstrum envelope after Formant Depth & Shift. */
                            const float srcMean = bandMeanDb(envSrcRawDb_, sr);
                            if (fmode == 1)
                            {
                                for (int b = 0; b < kBins; ++b)
                                    baseTgt[b] = clampf(
                                        srcMean + mix * (envSrcRawDb_[b]
                                                         - srcMean),
                                        kDbMin, kDbMax);
                                warpEnvelopeDb(baseTgt, centerA, envTargetRawDb_);
                                targetValid = true;
                                if (corridorWanted)
                                {
                                    buildFormantCorridor(baseTgt, minA, maxA,
                                                         envTargetRawDb_,
                                                         envBandLoRawDb_,
                                                         envBandHiRawDb_);
                                    corridorThisFrame = true;
                                }
                            }
                            else
                            {
                                const float rem = 1.0f - mix;
                                for (int b = 0; b < kBins; ++b)
                                    envTargetRawDb_[b] = clampf(
                                        srcMean + rem * (envSrcRawDb_[b]
                                                         - srcMean),
                                        kDbMin, kDbMax);
                                targetValid = true;
                            }
                        }
                    }
                }
            }
            else if (voiceActive && fmode != 0 && (showSrcK_ || showNnK_))
            {
                float srcK[64] = {};
                float nnK[64] = {};
                float factor = 1.0f;
                const int nk = tel->getFormantDiag(srcK, nnK, 64, &factor);
                if (nk > 0)
                {
                    if (nnCurveAllowed)
                    {
                        for (int i = 0; i < nk && i < 64; ++i)
                            if (std::fabs(nnK[i]) > 1.0e-6f)
                                nnValid = true;
                    }

                    const int order = std::min(nk, 64);
                    computeLpcEnvelopeDb(srcK, order, sr, 1.0f, 1.0f,
                                         envSrcRawDb_);

                    /* One shared offset against the input spectrum so the
                     * Src vs NN level difference stays visible. */
                    double sum = 0.0;
                    int cnt = 0;
                    for (int b = 1; b < kBins; ++b)
                    {
                        const float f = static_cast<float>(b)
                                      * static_cast<float>(sr)
                                      / static_cast<float>(kFftSize);
                        if (f < 100.0f || f > 5000.0f)
                            continue;
                        sum += static_cast<double>(specInDb_[b])
                             - static_cast<double>(envSrcRawDb_[b]);
                        ++cnt;
                    }
                    const float off = (cnt > 0)
                        ? static_cast<float>(sum / cnt) : 0.0f;
                    for (int b = 0; b < kBins; ++b)
                        envSrcRawDb_[b] += off;

                    envValid = true;

                    /* WP-101: effective applied curve in the LPC path. */
                    const bool useNn = nnCurveAllowed && nnValid;
                    const float* baseK = useNn ? nnK : srcK;
                    const float srcMean = bandMeanDb(envSrcRawDb_, sr);
                    if (fmode == 1)
                    {
                        const float mixEff = static_cast<float>(
                            pl_lpc_mix_curve(static_cast<double>(mix)));
                        computeLpcEnvelopeDb(baseK, order, sr, mixEff, mix,
                                             baseTgt);
                        const float tgtMean = bandMeanDb(baseTgt, sr);
                        const float levelShift = useNn
                            ? (off * mix + (srcMean - tgtMean) * (1.0f - mix))
                            : (srcMean - tgtMean);
                        for (int b = 0; b < kBins; ++b)
                            baseTgt[b] += levelShift;
                        warpEnvelopeDb(baseTgt, centerA, envTargetRawDb_);
                        targetValid = true;
                        nnActive_ = useNn;
                        if (corridorWanted)
                        {
                            buildFormantCorridor(baseTgt, minA, maxA,
                                                 envTargetRawDb_,
                                                 envBandLoRawDb_,
                                                 envBandHiRawDb_);
                            corridorThisFrame = true;
                        }
                    }
                    else /* fmode == 2 (Flatten) */
                    {
                        const float remMix = 1.0f - mix;
                        const float remEff = static_cast<float>(
                            pl_lpc_mix_curve(static_cast<double>(remMix)));
                        computeLpcEnvelopeDb(srcK, order, sr, remEff, remMix,
                                             envTargetRawDb_);
                        const float tgtMean = bandMeanDb(envTargetRawDb_, sr);
                        const float levelShift = srcMean - tgtMean;
                        for (int b = 0; b < kBins; ++b)
                            envTargetRawDb_[b] += levelShift;
                        targetValid = true;
                    }
                    (void)factor;
                }
            }
            /* WP-110b: Voice Character tilt in the target curve (all 5
             * engines, Preserve and Flat), coupled to Humanize Amount
             * (effVc = humAmt * vcAmt). Pure UI math from the same
             * keytracking/base-slot formula as the audio path. */
            if (targetValid && effVc > 0.001f)
                {
                    float tilts[PL_VOICE_CHAR_MAX_VOICES];
                    int nTilt = 0;
                    float sumTilt = 0.0f;
                    for (int v = 0; v < PL_VOICE_CHAR_MAX_VOICES; ++v)
                    {
                        if (ui.voiceState[v] == PL_VOICE_IDLE
                            || !(ui.voiceFactor[v] > 0.0f))
                            continue;
                        const float vf0 = (effSrcF0 > 0.0f)
                            ? effSrcF0 * ui.voiceFactor[v] : 0.0f;
                        tilts[nTilt++] = pl_voice_char_tilt_db(
                            effVc, vf0,
                            pl_humanize_char_base_tilt_norm(v) * effVc);
                        sumTilt += tilts[nTilt - 1];
                    }
                    if (nTilt == 0)
                    {
                        const float vf0 = (effSrcF0 > 0.0f)
                            ? effSrcF0 * fallbackFactor : 0.0f;
                        tilts[0] = pl_voice_char_tilt_db(
                            effVc, vf0,
                            pl_humanize_char_base_tilt_norm(0) * effVc);
                        nTilt = 1;
                        sumTilt = tilts[0];
                    }
                    float minTilt = tilts[0];
                    float maxTilt = tilts[0];
                    for (int i = 1; i < nTilt; ++i)
                    {
                        minTilt = std::min(minTilt, tilts[i]);
                        maxTilt = std::max(maxTilt, tilts[i]);
                    }
                    const float avgTilt = sumTilt / static_cast<float>(nTilt);
                    const bool tiltSpread = (maxTilt - minTilt) > 0.5f;
                    for (int b = 0; b < kBins; ++b)
                    {
                        const float freqHz = static_cast<float>(b)
                                           * static_cast<float>(sr)
                                           / static_cast<float>(kFftSize);
                        const float avgMag = pl_voice_char_tilt_mag_db(
                            avgTilt, freqHz, sr);
                        const float baseTgt = envTargetRawDb_[b];
                        envTargetRawDb_[b] = clampf(baseTgt + avgMag,
                                                    kDbMin, kDbMax);
                        if (tiltSpread)
                        {
                            const float minMag = pl_voice_char_tilt_mag_db(
                                minTilt, freqHz, sr);
                            const float maxMag = pl_voice_char_tilt_mag_db(
                                maxTilt, freqHz, sr);
                            if (corridorThisFrame)
                            {
                                envBandLoRawDb_[b] = clampf(
                                    envBandLoRawDb_[b] + minMag,
                                    kDbMin, kDbMax);
                                envBandHiRawDb_[b] = clampf(
                                    envBandHiRawDb_[b] + maxMag,
                                    kDbMin, kDbMax);
                            }
                            else
                            {
                                envBandLoRawDb_[b] = clampf(
                                    baseTgt + minMag, kDbMin, kDbMax);
                                envBandHiRawDb_[b] = clampf(
                                    baseTgt + maxMag, kDbMin, kDbMax);
                            }
                        }
                    }
                    if (tiltSpread)
                        corridorThisFrame = true;
            }

            if (envValid)
            {
                if (!envSmoothInit_)
                {
                    std::memcpy(envSrcSm_, envSrcRawDb_, sizeof(envSrcSm_));
                    envSmoothInit_ = true;
                }
                else
                {
                    for (int b = 0; b < kBins; ++b)
                        envSrcSm_[b] += (envSrcRawDb_[b] - envSrcSm_[b])
                                      * alpha;
                }
            }

            /* WP-101: violet Target curve smoothing (same 1-pole as Src). */
            if (targetValid)
            {
                if (!targetSmInit_)
                {
                    std::memcpy(envTargetSm_, envTargetRawDb_,
                                sizeof(envTargetSm_));
                    targetSmInit_ = true;
                }
                else
                {
                    for (int b = 0; b < kBins; ++b)
                        envTargetSm_[b] += (envTargetRawDb_[b] - envTargetSm_[b])
                                         * alpha;
                }
            }
            else
            {
                for (int b = 0; b < kBins; ++b)
                    envTargetSm_[b] += (kDbMin - envTargetSm_[b]) * alpha;
            }

            /* WP-101: Multi-Voice Formant Corridor smoothing. */
            if (corridorThisFrame)
            {
                if (!bandSmActive_)
                {
                    std::memcpy(envBandLoSm_, envBandLoRawDb_,
                                sizeof(envBandLoSm_));
                    std::memcpy(envBandHiSm_, envBandHiRawDb_,
                                sizeof(envBandHiSm_));
                    bandSmActive_ = true;
                }
                else
                {
                    for (int b = 0; b < kBins; ++b)
                    {
                        envBandLoSm_[b] += (envBandLoRawDb_[b] - envBandLoSm_[b])
                                         * alpha;
                        envBandHiSm_[b] += (envBandHiRawDb_[b] - envBandHiSm_[b])
                                         * alpha;
                    }
                }
            }
            else
            {
                for (int b = 0; b < kBins; ++b)
                {
                    envBandLoSm_[b] += (kDbMin - envBandLoSm_[b]) * alpha;
                    envBandHiSm_[b] += (kDbMin - envBandHiSm_[b]) * alpha;
                }
                bandSmActive_ = false;
            }
        }
        if (!envValid)
        {
            for (int b = 0; b < kBins; ++b)
                envSrcSm_[b] += (kDbMin - envSrcSm_[b]) * alpha;
        }
    }
    else if (!curvesAtFloor_ && now - lastAudioTime_ > 0.10)
    {
        /* Audio stopped / host paused: no FFT work, just glide to the floor
         * and then do nothing until new audio arrives. */
        decayToFloor(alpha);
        if (allAtFloor())
            curvesAtFloor_ = true;
    }
}



void DpfVizStage::drawStageHeader(DpfVizHost& host, ImVec2 pos, ImVec2 size)
{
    (void)host;
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const char* const tabs[TabCount] =
        { "Pitch & Piano", "Spectrum & Formant", "Waterfall", "Engine X-Ray" };
    const char* const tabsShort[TabCount] =
        { "Pitch", "Spectrum", "Waterfall", "X-Ray" };
    const bool narrow = size.x < 900.0f;
    float x = pos.x + 12.0f;
    ImGui::PushID("stageTabs");
    for (int i = 0; i < TabCount; ++i)
    {
        const char* const tabLabel = narrow ? tabsShort[i] : tabs[i];
        const float w = textWidth(tabLabel, 11.5f, uiFont()) + 18.0f;
        ImGui::PushID(i);
        if (segButton(dl, "##tab", ImVec2(x, pos.y + 7.0f),
                      ImVec2(w, 26.0f), tabLabel, tab_ == i, t.cyan))
            setTab(i);
        ImGui::PopID();
        x += w + 2.0f;
    }
    ImGui::PopID();
    const float tabsEndX = x;

    /* Subtle divider under the 40 px header band. */
    dl->AddLine(ImVec2(pos.x + 1.0f, pos.y + 40.0f),
                ImVec2(pos.x + size.x - 1.0f, pos.y + 40.0f),
                ac(t.border, 0.7f), 1.0f);

    /* Contextual tools on the right. */
    const float right = pos.x + size.x - 12.0f;
    if (tab_ == TabPitch)
    {
        /* Paket I.4: four coloured layer toggles (same pill style as the
         * Spectrum tab). WP-109: a compact zoom stepper plus the Fit toggle
         * sits directly to their left. */
        const char* const labels[4] = { "In 1", "In 2", "MIDI", "Voices" };
        const ImU32 cols[4] = { t.cyan, t.blue, t.amber, t.emerald };
        bool* states[4] = { &showPitchIn1_, &showPitchIn2_,
                            &showPitchMidi_, &showPitchVoices_ };
        float pillsW = 0.0f;
        for (int i = 0; i < 4; ++i)
            pillsW += textWidth(labels[i], 9.5f) + 14.0f + 4.0f;

        /* WP-109 polish: one grouped capsule around [- | readout | + | Fit]
         * with a "Zoom:" prefix and a crisp separator before the layer pills,
         * matching the "FFT Bins:" / "Source:" Dark-Lab header style. */
        const float capY = pos.y + 7.0f;
        const float capH = 26.0f;
        const float minusW = 22.0f;
        const float readoutW = 50.0f;
        const float plusW = 22.0f;
        const float fitW = textWidth("Fit", 9.5f) + 14.0f;
        const float capsuleW = minusW + readoutW + plusW + fitW;
        const float zoomLabelW = textWidth("Zoom:", 10.0f, monoFont()) + 6.0f;
        const float sepGap = 18.0f;
        const float groupW = zoomLabelW + capsuleW + sepGap + pillsW;
        const float gx = std::max(tabsEndX + 8.0f, right - groupW);
        const float cx = gx + zoomLabelW;

        text(dl, ImVec2(gx, pos.y + 14.0f), t.textMuted, "Zoom:", 10.0f,
             monoFont());

        const ImVec2 cmin(cx, capY);
        const ImVec2 cmax(cx + capsuleW, capY + capH);
        dl->AddRectFilled(cmin, cmax, t.bgInput, 3.0f);

        ImGui::PushID("pitchZoom");
        float bx = cx;
        if (segButton(dl, "##zoomOut", ImVec2(bx, capY),
                      ImVec2(minusW, capH), "-", false, t.cyan,
                      pitchZoomMode_ != PitchZoomFull,
                      "Zoom out (more octaves, Ctrl+Wheel)"))
            stepPitchZoom(-1, 0.5f);
        bx += minusW;

        /* Readout sits seamlessly inside the capsule (no inner box). */
        char zbuf[16];
        ImU32 zcol = t.text;
        if (pitchZoomMode_ == PitchZoomFit)
        {
            std::snprintf(zbuf, sizeof(zbuf), "%.1f Oct",
                          (pitchViewHi_ - pitchViewLo_) / 12.0f);
            zcol = t.textSecond;
        }
        else if (pitchZoomMode_ == PitchZoomFull)
        {
            std::snprintf(zbuf, sizeof(zbuf), "Full");
        }
        else
        {
            std::snprintf(zbuf, sizeof(zbuf), "%d Oct", pitchZoomMode_);
        }
        const float ztw = textWidth(zbuf, 9.5f, monoFont());
        text(dl, ImVec2(bx + 0.5f * (readoutW - ztw), capY + 7.0f),
             zcol, zbuf, 9.5f, monoFont());
        bx += readoutW;

        if (segButton(dl, "##zoomIn", ImVec2(bx, capY),
                      ImVec2(plusW, capH), "+", false, t.cyan,
                      pitchZoomMode_ != PitchZoom1Oct,
                      "Zoom in (fewer octaves, Ctrl+Wheel)"))
            stepPitchZoom(1, 0.5f);
        bx += plusW;

        if (segButton(dl, "##fit", ImVec2(bx, capY),
                      ImVec2(fitW, capH), "Fit",
                      pitchZoomMode_ == PitchZoomFit, t.cyan, true,
                      "Auto-Fit zoom & scroll to visible notes"))
        {
            if (pitchZoomMode_ == PitchZoomFit)
            {
                disengagePitchFit();
            }
            else
            {
                /* Re-engaging Fit glides on from the current view. */
                pitchZoomMode_ = PitchZoomFit;
                pitchFitInitialized_ = true;
            }
        }
        ImGui::PopID();

        /* Thin inner cell dividers, then the crisp outer capsule outline on
         * top so the active Fit highlight never eats the border. */
        const float divTop = pos.y + 10.0f;
        const float divBot = pos.y + 30.0f;
        dl->AddLine(ImVec2(cx + minusW, divTop),
                    ImVec2(cx + minusW, divBot), t.border, 1.0f);
        dl->AddLine(ImVec2(cx + minusW + readoutW, divTop),
                    ImVec2(cx + minusW + readoutW, divBot), t.border, 1.0f);
        dl->AddLine(ImVec2(cx + minusW + readoutW + plusW, divTop),
                    ImVec2(cx + minusW + readoutW + plusW, divBot),
                    t.border, 1.0f);
        dl->AddRect(cmin, cmax, t.border, 3.0f, 0, 1.0f);

        /* Clear vertical separator between the Zoom capsule and the layer
         * legend pills, centered in the 18 px gap. */
        dl->AddLine(ImVec2(cx + capsuleW + 9.0f, divTop),
                    ImVec2(cx + capsuleW + 9.0f, divBot),
                    ac(t.borderStrong, 0.85f), 1.0f);

        if (!narrow)
        {
            const char* const hint = "6 s History · Clickable keyboard";
            const float hintTw = textWidth(hint, 10.0f, monoFont());
            if (gx - hintTw - 12.0f > tabsEndX + 8.0f)
                text(dl, ImVec2(gx - hintTw - 12.0f, pos.y + 14.0f),
                     t.textMuted, hint, 10.0f, monoFont());
        }

        float lx = cx + capsuleW + sepGap;
        if (lx < pos.x + 12.0f)
            lx = pos.x + 12.0f;

        ImGui::PushID("pitchLayers");
        for (int i = 0; i < 4; ++i)
        {
            const float pw = textWidth(labels[i], 9.5f) + 14.0f;
            ImGui::PushID(i);
            if (segButton(dl, "##pill", ImVec2(lx, pos.y + 9.0f),
                          ImVec2(pw, 22.0f), labels[i], *states[i], cols[i]))
                *states[i] = !*states[i];
            ImGui::PopID();
            lx += pw + 4.0f;
        }
        ImGui::PopID();
    }
    else if (tab_ == TabSpectrum)
    {
        const char* const bins[3] = { "Off", "Collisions", "All Bins" };
        const float binsW = narrow ? 150.0f : 210.0f;
        const float binsLabelW = textWidth("FFT Bins:", 10.0f, monoFont()) + 6.0f;
        const int motor = static_cast<int>(
            host.vizParam(PL_PARAM_ENGINE_MOTOR) + 0.5f);
        const bool isVocoder = (motor == 0);
        const int fmode = static_cast<int>(
            host.vizParam(PL_PARAM_FORMANT_MODE) + 0.5f);
        const int fmodel = static_cast<int>(
            host.vizParam(PL_PARAM_FORMANT_MODEL) + 0.5f);
        /* WP-101 / WP-103: pill 4 is NN-k64 on an active LPC NN model,
         * otherwise the effective applied Target curve. Pill 3 distinguishes
         * Cepstrum LPC (Ceps-k64) from Classic LPC (Src-k64). */
        const PL_ParamDesc* fmDesc = pl_params_at(PL_PARAM_FORMANT_MODEL);
        const int cepsIdx = (fmDesc != nullptr && fmDesc->nChoices > 1)
                                ? (fmDesc->nChoices - 1) : -1;
        const bool isCepsLpc = !isVocoder && (fmode == 1 && fmodel == cepsIdx);
        const bool nnLabel = !isVocoder && (fmode == 1 && fmodel > 0
                                            && fmodel != cepsIdx);
        const char* const legend[4] = {
            "In", "Out",
            isVocoder ? "Cepstrum" : (isCepsLpc ? "Ceps-k64" : "Src-k64"),
            nnLabel ? "NN-k64" : "Target"
        };
        ImU32 legendCol[4] = { t.blue, t.emerald, t.cyan, t.violet };
        /* WP-81f / WP-89 / WP-101: keep the pills clickable and their layout
         * stable, but mute the curves that cannot be produced. */
        if (fmode == 0)
            legendCol[2] = ac(t.cyan, 0.35f);
        if (fmode == 0)
            legendCol[3] = ac(t.violet, 0.35f);
        float legendW = 0.0f;
        for (int i = 0; i < 4; ++i)
            legendW += textWidth(legend[i], 9.5f) + 14.0f + 4.0f;
        const float groupW = binsLabelW + binsW + 10.0f + legendW;
        float gx = right - groupW;
        if (gx < pos.x + 12.0f)
            gx = pos.x + 12.0f;

        text(dl, ImVec2(gx, pos.y + 14.0f), t.textMuted, "FFT Bins:", 10.0f,
             monoFont());
        segmented("specBins", ImVec2(gx + binsLabelW, pos.y + 7.0f),
                  ImVec2(binsW, 26.0f), bins, 3, &binsMode_, t.amber);

        float lx = gx + binsLabelW + binsW + 10.0f;
        ImGui::PushID("specLayers");
        auto legendPill = [&](const char* id, const char* label, bool active,
                              ImU32 col) {
            const float pw = textWidth(label, 9.5f) + 14.0f;
            const bool hit = segButton(dl, id, ImVec2(lx, pos.y + 9.0f),
                                       ImVec2(pw, 22.0f), label, active, col);
            lx += pw + 4.0f;
            return hit;
        };
        if (legendPill("##in", legend[0], showIn_, legendCol[0]))
            showIn_ = !showIn_;
        if (legendPill("##out", legend[1], showOut_, legendCol[1]))
            showOut_ = !showOut_;
        if (legendPill("##src", legend[2], showSrcK_, legendCol[2]))
            showSrcK_ = !showSrcK_;
        if (legendPill("##nn", legend[3], showNnK_, legendCol[3]))
            showNnK_ = !showNnK_;
        ImGui::PopID();
    }
    else if (tab_ == TabWaterfall)
    {
        const char* const src[3] = { "Output", "Input 1", "Harm/Perc" };
        const float w = narrow ? 190.0f : 210.0f;
        text(dl, ImVec2(right - w - 62.0f, pos.y + 14.0f), t.textMuted,
             "Source:", 10.0f, monoFont());
        segmented("wfSource", ImVec2(right - w, pos.y + 7.0f), ImVec2(w, 26.0f),
                  src, 3, &wfSource_, t.cyan);
    }
    else
    {
        const char* const hint = narrow ? "PL_UiState · 60 Hz"
                                        : "Atomic PL_UiState · Lock-free";
        const float tw = textWidth(hint, 10.0f, monoFont());
        text(dl, ImVec2(right - tw, pos.y + 14.0f), t.textMuted, hint, 10.0f,
             monoFont());
    }
}



/* ------------------------------------------------------------------ */
/*                              Public draw                           */
/* ------------------------------------------------------------------ */
void DpfVizStage::draw(DpfVizHost& host, ImVec2 pos, ImVec2 size, float dt)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    lastDt_ = dt;

    /* WP-120: pause the heavy 60 Hz analyzers and history sampling while the
     * host renders faster than real time. */
    offlinePaused_ = false;
    {
        const DpfTelemetryBridge* const tel = host.vizTelemetry();
        offlinePaused_ = (tel != nullptr && tel->isOfflineBounce(host.vizNowNs()));
    }

    /* WP-89: leaving the spectrum tab mid-drag must not leave the host edit
     * gesture open or the split line stuck to the cursor. */
    if (tab_ != TabSpectrum || offlinePaused_) cancelSplitDrag(host);

    if (offlinePaused_ && previewHeldNote_ >= 0) {
        host.vizPreviewNote(previewHeldNote_, false);
        previewHeldNote_ = -1;
    }

    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgPlugin, t.border,
          4.0f, 1.0f);
    drawStageHeader(host, pos, size);

    PL_UiState ui {};
    bool haveUi = false;
    if (host.vizTelemetry() != nullptr)
        haveUi = host.vizTelemetry()->getUi(ui);

    /* Sample the pitch history at ~60 Hz (paused during an offline bounce). */
    if (!offlinePaused_) {
        sampleAccum_ += dt;
        const float perc = haveUi ? ui.bbPercRms : 0.0f;
        const bool hit = perc > 0.02f && perc > lastPercRms_ * 1.6f;
        if (sampleAccum_ >= (1.0f / 60.0f) || histCount_ == 0) {
            pushHistory(ui, perc, host.vizParam(PL_PARAM_A4));
            hist_[(histWrite_ - 1 + kHistoryCapacity) % kHistoryCapacity].percHit = hit ? 1 : 0;
            lastPercRms_ = perc;
            sampleAccum_ = 0.0f;
        }
    }

    const ImVec2 content(pos.x + 10.0f, pos.y + 48.0f);
    const ImVec2 csize(size.x - 20.0f, size.y - 58.0f);
    if (csize.y < 40.0f)
        return;

    switch (tab_)
    {
    case TabPitch:     drawPitch(host, content, csize, ui); break;
    case TabSpectrum:  drawSpectrum(host, content, csize, ui); break;
    case TabWaterfall: drawWaterfall(host, content, csize, ui); break;
    case TabXray:      drawXray(host, content, csize, ui); break;
    default: break;
    }
}

} // namespace pldpf
