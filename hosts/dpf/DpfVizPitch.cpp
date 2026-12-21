/*
 * PitchLab - DPF Lab UI visualization: Pitch & Piano-Roll tab.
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

using namespace viz_detail;

/* WP-91: pure Pitch Min/Max geometry (see header). Clamps to the visible
 * log-frequency axis, swaps reversed bounds and falls back to A4 = 440 Hz. */
DpfVizStage::PitchBounds DpfVizStage::computePitchBounds(float minHz,
                                                         float maxHz,
                                                         float a4)
{
    PitchBounds pb {};
    pb.valid = true;

    if (!std::isfinite(a4) || a4 <= 0.0f)
        a4 = 440.0f;
    if (!std::isfinite(minHz))
        minHz = kFMin;
    if (!std::isfinite(maxHz))
        maxHz = kFMax;
    if (minHz > maxHz)
    {
        const float tmp = minHz;
        minHz = maxHz;
        maxHz = tmp;
    }

    pb.minHz = clampf(minHz, kFMin, kFMax);
    pb.maxHz = clampf(maxHz, kFMin, kFMax);
    if (pb.minHz > pb.maxHz)
        pb.minHz = pb.maxHz;

    pb.minMidi = 69.0f + 12.0f * std::log2(pb.minHz / a4);
    pb.maxMidi = 69.0f + 12.0f * std::log2(pb.maxHz / a4);
    pb.minFrac = std::log(pb.minHz / kFMin) / std::log(kFMax / kFMin);
    pb.maxFrac = std::log(pb.maxHz / kFMin) / std::log(kFMax / kFMin);
    return pb;
}

/* ------------------------------------------------------------------ */
/*           WP-109: Piano-Roll vertical zoom & Auto-Fit               */
/* ------------------------------------------------------------------ */
float DpfVizStage::pitchZoomSpanSemis(int mode)
{
    switch (mode)
    {
    case PitchZoom1Oct: return 12.0f;
    case PitchZoom2Oct: return 24.0f;
    case PitchZoom3Oct: return 36.0f;
    case PitchZoom4Oct: return 48.0f;
    case PitchZoomFull: return kPitchFullSpan;
    default:            return 24.0f;
    }
}

int DpfVizStage::nearestPitchZoomStep(float spanSemis)
{
    int best = PitchZoom1Oct;
    float bestDist = std::fabs(spanSemis - pitchZoomSpanSemis(best));
    for (int m = static_cast<int>(PitchZoom1Oct) + 1;
         m <= static_cast<int>(PitchZoomFull); ++m)
    {
        const float dist = std::fabs(spanSemis - pitchZoomSpanSemis(m));
        if (dist < bestDist)
        {
            bestDist = dist;
            best = m;
        }
    }
    return best;
}

DpfVizStage::PitchFitTarget DpfVizStage::computePitchFitTarget(
    bool hasData, float dataMinMidi, float dataMaxMidi, bool hasLiveData,
    float liveCenterMidi, float timelineHeightPx, float currentLo,
    float currentHi)
{
    constexpr float kFitPadSemis = 2.5f;
    constexpr float kFitMinSpanSemis = 12.0f;
    constexpr float kFitMaxPxPerSemi = 16.0f;
    constexpr float kFitMinPxPerSemi = 1.0f;

    const float hPx = std::max(1.0f, timelineHeightPx);
    /* Readability floor: at least 1 px per semitone in Fit mode. */
    const float maxSpan = clampf(std::floor(hPx / kFitMinPxPerSemi),
                                 kFitMinSpanSemis, kPitchFullSpan);
    /* No over-zoom on a single note: at most 16 px per semitone. */
    const float minSpan = clampf(std::max(kFitMinSpanSemis,
                                          hPx / kFitMaxPxPerSemi),
                                 kFitMinSpanSemis, maxSpan);

    PitchFitTarget tgt {};
    tgt.valid = hasData;
    tgt.minSpan = minSpan;
    tgt.maxSpan = maxSpan;

    if (!hasData)
    {
        /* Hold the current viewport (silence) instead of jumping to C3..C5. */
        const float center = 0.5f * (currentLo + currentHi);
        const float span = clampf(currentHi - currentLo, minSpan, maxSpan);
        const float lo = clampf(center - 0.5f * span, kPitchFullLo,
                                kPitchFullHi - span);
        tgt.loMidi = lo;
        tgt.hiMidi = lo + span;
        return tgt;
    }

    const float dMin = clampf(dataMinMidi, kPitchFullLo, kPitchFullHi);
    const float dMax = clampf(dataMaxMidi, dMin, kPitchFullHi);
    const float wantSpan = (dMax - dMin) + 2.0f * kFitPadSemis;
    const float span = clampf(wantSpan, minSpan, maxSpan);
    /* When the notes do not fit the readability floor, follow the newest
     * sample instead of the middle of the whole 6 s window. */
    const float center = (wantSpan > maxSpan && hasLiveData)
        ? clampf(liveCenterMidi, kPitchFullLo, kPitchFullHi)
        : 0.5f * (dMin + dMax);
    const float lo = clampf(center - 0.5f * span, kPitchFullLo,
                            kPitchFullHi - span);
    tgt.loMidi = lo;
    tgt.hiMidi = lo + span;
    return tgt;
}

void DpfVizStage::stepPitchFitViewport(float targetLo, float targetHi,
                                       float minSpan, float maxSpan, float dt,
                                       float* ioLo, float* ioHi)
{
    constexpr float kFitExpandTauSec = 0.12f;
    constexpr float kFitShrinkTauSec = 0.80f;
    constexpr float kFitDeadbandSemis = 0.50f;

    const float safeDt = clampf(dt, 0.0f, 0.25f);
    const float aExpand = (safeDt > 0.0f)
        ? (1.0f - std::exp(-safeDt / kFitExpandTauSec)) : 0.0f;
    const float aShrink = (safeDt > 0.0f)
        ? (1.0f - std::exp(-safeDt / kFitShrinkTauSec)) : 0.0f;

    float lo = *ioLo;
    float hi = *ioHi;

    /* Asymmetric per-edge damping: catch new notes fast, release old
     * extremes calmly with an inward deadband against vibrato chatter. */
    if (targetLo < lo)
        lo += (targetLo - lo) * aExpand;      /* expanding down - fast */
    else if (targetLo - lo > kFitDeadbandSemis)
        lo += (targetLo - lo) * aShrink;      /* shrinking up - calm */

    if (targetHi > hi)
        hi += (targetHi - hi) * aExpand;      /* expanding up - fast */
    else if (hi - targetHi > kFitDeadbandSemis)
        hi += (targetHi - hi) * aShrink;      /* shrinking down - calm */

    lo = clampf(lo, kPitchFullLo, kPitchFullHi - minSpan);
    hi = clampf(hi, kPitchFullLo + minSpan, kPitchFullHi);

    if (hi - lo > maxSpan)
    {
        const float tc = 0.5f * (targetLo + targetHi);
        lo = clampf(tc - 0.5f * maxSpan, kPitchFullLo,
                    kPitchFullHi - maxSpan);
        hi = lo + maxSpan;
    }
    else if (hi - lo < minSpan)
    {
        const float cc = 0.5f * (lo + hi);
        lo = clampf(cc - 0.5f * minSpan, kPitchFullLo,
                    kPitchFullHi - minSpan);
        hi = lo + minSpan;
    }

    *ioLo = lo;
    *ioHi = hi;
}

void DpfVizStage::syncPitchScrollFromView()
{
    const float span = clampf(pitchViewHi_ - pitchViewLo_, 1.0f,
                              kPitchFullSpan);
    const float scrollSpan = kPitchFullSpan - span;
    pitchScroll_ = (scrollSpan > 1.0e-4f)
        ? clampf((pitchViewLo_ - kPitchFullLo) / scrollSpan, 0.0f, 1.0f)
        : 0.5f;
}

void DpfVizStage::applyPitchScrollToView()
{
    if (pitchZoomMode_ == PitchZoomFit)
        return;
    const float span = pitchZoomSpanSemis(pitchZoomMode_);
    const float scrollSpan = std::max(0.0f, kPitchFullSpan - span);
    pitchViewLo_ = kPitchFullLo + clampf(pitchScroll_, 0.0f, 1.0f) * scrollSpan;
    pitchViewHi_ = pitchViewLo_ + span;
}

void DpfVizStage::setPitchZoomMode(int mode)
{
    if (mode < 0)
        mode = 0;
    if (mode >= static_cast<int>(PitchZoomCount))
        mode = static_cast<int>(PitchZoomCount) - 1;
    if (mode == pitchZoomMode_)
        return;
    pitchZoomMode_ = mode;
    if (mode == PitchZoomFit)
        return;

    /* Keep the current centre when switching into a fixed step. */
    const float center = 0.5f * (pitchViewLo_ + pitchViewHi_);
    const float span = pitchZoomSpanSemis(mode);
    pitchViewLo_ = clampf(center - 0.5f * span, kPitchFullLo,
                          kPitchFullHi - span);
    pitchViewHi_ = pitchViewLo_ + span;
    syncPitchScrollFromView();
}

void DpfVizStage::disengagePitchFit()
{
    if (pitchZoomMode_ != PitchZoomFit)
        return;
    setPitchZoomMode(nearestPitchZoomStep(pitchViewHi_ - pitchViewLo_));
}

void DpfVizStage::stepPitchZoom(int dir, float anchorNorm01)
{
    if (dir == 0)
        return;
    const float anchor = clampf(anchorNorm01, 0.0f, 1.0f);
    const float oldSpan = std::max(1.0f, pitchViewHi_ - pitchViewLo_);
    const float anchorMidi = pitchViewLo_ + anchor * oldSpan;

    int targetMode = pitchZoomMode_;
    if (pitchZoomMode_ == PitchZoomFit)
    {
        /* Leaving Fit picks the next narrower (dir > 0) or wider (dir < 0)
         * discrete step relative to the live span. */
        if (dir > 0)
        {
            targetMode = static_cast<int>(PitchZoom1Oct);
            for (int m = static_cast<int>(PitchZoomFull);
                 m >= static_cast<int>(PitchZoom1Oct); --m)
            {
                if (pitchZoomSpanSemis(m) < oldSpan - 0.5f)
                {
                    targetMode = m;
                    break;
                }
            }
        }
        else
        {
            targetMode = static_cast<int>(PitchZoomFull);
            for (int m = static_cast<int>(PitchZoom1Oct);
                 m <= static_cast<int>(PitchZoomFull); ++m)
            {
                if (pitchZoomSpanSemis(m) > oldSpan + 0.5f)
                {
                    targetMode = m;
                    break;
                }
            }
        }
    }
    else
    {
        targetMode = std::max<int>(static_cast<int>(PitchZoom1Oct),
                                   std::min<int>(static_cast<int>(PitchZoomFull),
                                                 pitchZoomMode_ - dir));
    }

    const float newSpan = pitchZoomSpanSemis(targetMode);
    pitchZoomMode_ = targetMode;
    pitchViewLo_ = clampf(anchorMidi - anchor * newSpan, kPitchFullLo,
                          kPitchFullHi - newSpan);
    pitchViewHi_ = pitchViewLo_ + newSpan;
    syncPitchScrollFromView();
}



/* ------------------------------------------------------------------ */
/*                          Pitch & Piano                             */
/* ------------------------------------------------------------------ */
void DpfVizStage::drawPitch(DpfVizHost& host, ImVec2 pos, ImVec2 size,
                            const PL_UiState& ui)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const float kbdW = clampf(size.x * 0.085f, 62.0f, 96.0f);
    const float sbW = 9.0f;
    const ImVec2 kbdMin(pos.x, pos.y);
    const ImVec2 kbdMax(kbdMin.x + kbdW, pos.y + size.y);
    const ImVec2 tlMin(kbdMax.x + 8.0f, kbdMin.y);
    const ImVec2 tlMax(pos.x + size.x - (sbW + 6.0f), kbdMax.y);
    const ImVec2 sbMin(tlMax.x + 6.0f, kbdMin.y);
    const ImVec2 sbMax(sbMin.x + sbW, kbdMax.y);

    panel(dl, kbdMin, kbdMax, t.bgInput, t.border, 3.0f, 1.0f);
    panel(dl, tlMin, tlMax, t.bgInput, t.border, 3.0f, 1.0f);

    const float h = kbdMax.y - kbdMin.y;

    /* WP-109: the timeline inner rect is computed up front so the Auto-Fit
     * geometry already knows the available pixel height (trr.h). */
    const Rect trr { tlMin.x + 30.0f, tlMin.y + 6.0f,
                     (tlMax.x - 10.0f) - (tlMin.x + 30.0f),
                     (tlMax.y - 8.0f) - (tlMin.y + 6.0f) };

    /* The visible pitch window is scrollable over C1..C8. The wheel and the
     * scrollbar on the right move the window, Ctrl+Wheel steps the zoom. */
    ImGuiIO& io = ImGui::GetIO();
    /* Paket I.4: never let the wheel inside a modal (Help / Parameter Matrix)
     * or any combo popup scroll the Piano-Roll underneath. */
    if (!ImGui::IsAnyItemActive()
        && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)
        && ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows)
        && ImGui::IsMouseHoveringRect(ImVec2(pos.x, pos.y),
                                      ImVec2(pos.x + size.x, pos.y + size.y)))
    {
        if (io.MouseWheel != 0.0f)
        {
            if (io.KeyCtrl)
            {
                /* Anchor the discrete zoom step on the pitch under the
                 * cursor so the note under the mouse does not jump. */
                const float anchor = clampf(
                    (trr.y + trr.h - io.MousePos.y) / std::max(1.0f, trr.h),
                    0.0f, 1.0f);
                stepPitchZoom(io.MouseWheel > 0.0f ? 1 : -1, anchor);
            }
            else
            {
                /* Paket I.4b: wheel UP moves toward higher notes; ~4
                 * semitones per notch. The first notch leaves Auto-Fit. */
                if (pitchZoomMode_ == PitchZoomFit)
                    disengagePitchFit();
                const float span = pitchZoomSpanSemis(pitchZoomMode_);
                pitchViewLo_ = clampf(pitchViewLo_ + io.MouseWheel * 4.0f,
                                      kPitchFullLo, kPitchFullHi - span);
                pitchViewHi_ = pitchViewLo_ + span;
                syncPitchScrollFromView();
            }
        }
    }

    /* WP-109: update the vertical viewport - live Auto-Fit over the enabled
     * layers, or the exact span of the selected discrete step. */
    const double a4Val = host.vizParam(PL_PARAM_A4);
    const double a4 = (a4Val > 0.0) ? a4Val : 440.0;
    const int n = std::min(histCount_, 360);

    auto histAt = [&](int ageFromNewest) -> const PitchSample& {
        int idx = (histWrite_ - 1 - ageFromNewest + kHistoryCapacity * 2)
                % kHistoryCapacity;
        return hist_[idx];
    };

    if (pitchZoomMode_ == PitchZoomFit)
    {
        bool hasData = false;
        bool hasLiveData = false;
        float dataMin = 0.0f, dataMax = 0.0f;
        float liveMin = 0.0f, liveMax = 0.0f;
        for (int k = 0; k < n; ++k)
        {
            const PitchSample& s = histAt(k);
            auto consider = [&](float m) {
                if (!std::isfinite(m))
                    return;
                const float cm = clampf(m, kPitchFullLo, kPitchFullHi);
                if (!hasData)
                {
                    dataMin = dataMax = cm;
                    hasData = true;
                }
                else
                {
                    dataMin = std::min(dataMin, cm);
                    dataMax = std::max(dataMax, cm);
                }
                if (k == 0)
                {
                    if (!hasLiveData)
                    {
                        liveMin = liveMax = cm;
                        hasLiveData = true;
                    }
                    else
                    {
                        liveMin = std::min(liveMin, cm);
                        liveMax = std::max(liveMax, cm);
                    }
                }
            };
            if (showPitchIn1_ && s.voiced && s.inF0 > 0.0f)
                consider(static_cast<float>(hzToMidi(s.inF0, a4)));
            if (s.freezeActive && s.freezeF0 > 20.0f)
                consider(static_cast<float>(hzToMidi(s.freezeF0, a4)));
            if (showPitchIn2_ && s.refActive && s.refF0 > 0.0f)
                consider(static_cast<float>(hzToMidi(s.refF0, a4)));
            if (showPitchMidi_)
                for (int v = 0; v < 16; ++v)
                    if (s.midiNote[v] >= 0)
                        consider(static_cast<float>(s.midiNote[v]));
            if (showPitchVoices_)
                for (int v = 0; v < 16; ++v)
                    if (s.voiceOutMidi[v] >= 0.0f)
                        consider(s.voiceOutMidi[v]);
        }

        const PitchFitTarget tgt = computePitchFitTarget(
            hasData, dataMin, dataMax, hasLiveData,
            0.5f * (liveMin + liveMax), trr.h, pitchViewLo_, pitchViewHi_);
        if (hasData && !pitchFitInitialized_)
        {
            /* First active note after startup snaps cleanly into frame. */
            pitchViewLo_ = tgt.loMidi;
            pitchViewHi_ = tgt.hiMidi;
            pitchFitInitialized_ = true;
        }
        else
        {
            stepPitchFitViewport(tgt.loMidi, tgt.hiMidi, tgt.minSpan,
                                 tgt.maxSpan, lastDt_, &pitchViewLo_,
                                 &pitchViewHi_);
        }
        syncPitchScrollFromView();
    }
    else
    {
        const float span = pitchZoomSpanSemis(pitchZoomMode_);
        pitchViewLo_ = clampf(pitchViewLo_, kPitchFullLo, kPitchFullHi - span);
        pitchViewHi_ = pitchViewLo_ + span;
        syncPitchScrollFromView();
    }

    const float viewLo = pitchViewLo_;
    const float viewHi = pitchViewHi_;
    const float viewSpan = std::max(1.0f, viewHi - viewLo);

    /* WP-109: one continuous fractional-MIDI -> Y mapping shared by the
     * keyboard and the timeline, so every trace aligns 1:1 with its key.
     * Unclamped on purpose: a trace that leaves the visible window is cut by
     * the clip rect instead of being flattened onto the border. */
    auto midiValY = [&](float m) {
        return trr.y + (1.0f - (m - viewLo) / viewSpan) * trr.h;
    };
    auto midiY = [&](double hz) {
        return midiValY(static_cast<float>(hzToMidi(hz, a4)));
    };

    auto activeNote = [&](int note) {
        if (ui.voiced && ui.note == note)
            return true;
        for (int v = 0; v < 16; ++v)
            if (ui.voiceState[v] != 0 && ui.voiceNote[v] == note)
                return true;
        return false;
    };

    /* WP-109: white-key lower/upper semitone offsets per pitch class. The
     * keys tile the continuous axis, so the keyboard stays glued to the
     * timeline at every zoom level. */
    auto whiteOffsets = [](int pc, float* loOff, float* hiOff) {
        switch (pc)
        {
        case 0:  *loOff = -0.5f; *hiOff = 1.0f;  break;  /* C */
        case 2:  *loOff = -1.0f; *hiOff = 1.0f;  break;  /* D */
        case 4:  *loOff = -1.0f; *hiOff = 0.5f;  break;  /* E */
        case 5:  *loOff = -0.5f; *hiOff = 1.0f;  break;  /* F */
        case 7:  *loOff = -1.0f; *hiOff = 1.0f;  break;  /* G */
        case 9:  *loOff = -1.0f; *hiOff = 1.0f;  break;  /* A */
        case 11: *loOff = -1.0f; *hiOff = 0.5f;  break;  /* B */
        default: *loOff = -0.5f; *hiOff = 0.5f;  break;
        }
    };

    /* Octave labels thin out automatically when zoomed to 4..7 octaves so
     * they never overlap on the keyboard or the timeline margin. */
    const float octH = (12.0f / viewSpan) * trr.h;
    const int octLabelStride = (octH >= 16.0f) ? 1 : ((octH >= 9.0f) ? 2 : 3);
    const int kbdNoteLo = std::max(24, static_cast<int>(std::floor(viewLo)) - 2);
    const int kbdNoteHi = std::min(108, static_cast<int>(std::ceil(viewHi)) + 2);

    dl->PushClipRect(ImVec2(kbdMin.x + 1.0f, kbdMin.y + 1.0f),
                     ImVec2(kbdMax.x - 1.0f, kbdMax.y - 1.0f), true);

    /* White keys. */
    for (int note = kbdNoteLo; note <= kbdNoteHi; ++note)
    {
        if (!isWhiteKey(note))
            continue;
        const int pc = ((note % 12) + 12) % 12;
        float loOff = 0.0f, hiOff = 0.0f;
        whiteOffsets(pc, &loOff, &hiOff);
        const float y0 = midiValY(static_cast<float>(note) + hiOff);
        const float y1 = midiValY(static_cast<float>(note) + loOff);
        const bool act = activeNote(note);
        const bool scaleTone = ui.harmonyMask != 0
            && (ui.harmonyMask & (uint16_t)(1u << pc)) != 0;
        ImU32 fill = act ? ac(t.emerald, 0.35f) : IM_COL32(0xE6, 0xED, 0xF3, 0x18);
        if (!act && ui.voiced && ui.note == note)
            fill = ac(t.cyan, 0.40f);
        else if (!act && scaleTone)
            fill = ac(t.emerald, 0.14f);
        dl->AddRectFilled(ImVec2(kbdMin.x + 1.0f, y0),
                          ImVec2(kbdMax.x - 1.0f, y1), fill, 1.0f);
        dl->AddLine(ImVec2(kbdMin.x, y0), ImVec2(kbdMax.x, y0),
                    ac(t.border, 0.9f), 1.0f);
        /* WP-81a: subtle root dot on the scale highlight (never on an active
         * played or voiced key, and only when the key is tall enough). */
        if (!act && scaleTone && pc == static_cast<int>(ui.harmonyRoot)
            && (y1 - y0) >= 7.0f)
            dl->AddCircleFilled(ImVec2(kbdMax.x - 6.0f, y0 + 5.0f), 2.0f,
                                ac(t.emerald, 0.85f));
        if (note % 12 == 0 && ((note / 12) % octLabelStride) == 0)
        {
            char nm[8];
            noteName(note, nm, sizeof(nm));
            text(dl, ImVec2(kbdMin.x + 4.0f, y0 + 2.0f), t.textMuted, nm,
                 9.5f, monoFont());
        }
    }

    /* Black keys (same continuous mapping, drawn on top of the white row). */
    for (int note = kbdNoteLo; note <= kbdNoteHi; ++note)
    {
        if (isWhiteKey(note))
            continue;
        const float y0 = midiValY(static_cast<float>(note) + 0.42f);
        const float y1 = midiValY(static_cast<float>(note) - 0.42f);
        const float bw = 0.62f * kbdW;
        const bool act = activeNote(note);
        const int pc = ((note % 12) + 12) % 12;
        const bool scaleTone = ui.harmonyMask != 0
            && (ui.harmonyMask & (uint16_t)(1u << pc)) != 0;
        ImU32 fill = act ? ac(t.emerald, 0.55f) : IM_COL32(0x0D, 0x11, 0x17, 0xFF);
        if (!act && ui.voiced && ui.note == note)
            fill = ac(t.cyan, 0.62f);
        else if (!act && scaleTone)
            fill = ac(t.emerald, 0.18f);
        dl->AddRectFilled(ImVec2(kbdMin.x + 1.0f, y0),
                          ImVec2(kbdMin.x + bw, y1), fill, 2.0f);
        dl->AddRect(ImVec2(kbdMin.x + 1.0f, y0),
                    ImVec2(kbdMin.x + bw, y1), t.border, 2.0f, 0, 1.0f);
    }

    dl->PopClipRect();

    /* Interactive keyboard: click/hold auditions a note. */
    ImGui::PushID("pianoKeys");
    ImGui::SetCursorScreenPos(kbdMin);
    ImGui::InvisibleButton("##keys", ImVec2(kbdW, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();
    ImGui::PopID();

    int clickedNote = -1;
    if (held || (hovered && ImGui::IsMouseDown(ImGuiMouseButton_Left)))
    {
        const ImVec2 mp = io.MousePos;
        /* Same continuous mapping as the drawing above. */
        const float hoverMidi = clampf(
            viewLo + (1.0f - (mp.y - trr.y) / std::max(1.0f, trr.h)) * viewSpan,
            kPitchFullLo, kPitchFullHi);
        /* Left part of the keyboard: prefer a black key close to the cursor. */
        if (mp.x < kbdMin.x + (kbdMax.x - kbdMin.x) * 0.62f)
        {
            const int ni = static_cast<int>(std::lround(hoverMidi));
            for (int dc = -1; dc <= 1 && clickedNote < 0; ++dc)
            {
                const int cand = ni + dc;
                if (cand < 24 || cand > 108 || isWhiteKey(cand))
                    continue;
                if (std::fabs(hoverMidi - static_cast<float>(cand)) <= 0.45f)
                    clickedNote = cand;
            }
        }
        /* Otherwise the white key whose span contains the cursor. */
        if (clickedNote < 0)
        {
            for (int note = 24; note <= 108; ++note)
            {
                if (!isWhiteKey(note))
                    continue;
                float loOff = 0.0f, hiOff = 0.0f;
                whiteOffsets(((note % 12) + 12) % 12, &loOff, &hiOff);
                const float keyLo = static_cast<float>(note) + loOff;
                const float keyHi = static_cast<float>(note) + hiOff;
                if (hoverMidi >= keyLo && hoverMidi <= keyHi)
                {
                    clickedNote = note;
                    break;
                }
            }
        }
    }

    if (held && clickedNote >= 0 && clickedNote != previewHeldNote_)
    {
        if (previewHeldNote_ >= 0)
            host.vizPreviewNote(previewHeldNote_, false);
        previewHeldNote_ = clickedNote;
        host.vizPreviewNote(clickedNote, true);
    }
    if (!held && previewHeldNote_ >= 0)
    {
        host.vizPreviewNote(previewHeldNote_, false);
        previewHeldNote_ = -1;
    }

    /* WP-81a/WP-81b: compact harmony/chord badge top-left of the timeline. */
    {
        const int pitchMode = static_cast<int>(
            host.vizParam(PL_PARAM_PITCH_SOURCE) + 0.5f);
        const int voicingIdx = static_cast<int>(
            host.vizParam(PL_PARAM_HARMONY_VOICING) + 0.5f);
        const char* voicingName = pl_params_choice_label(
            PL_PARAM_HARMONY_VOICING, voicingIdx);
        /* WP-100: kompakter Unison-Tag fuer die Harmony-/Poly-Badges. */
        const int uMode = static_cast<int>(
            host.vizParam(PL_PARAM_VOICE_UNISON) + 0.5f);
        char uTag[12];
        uTag[0] = '\0';
        if (uMode > 0)
            std::snprintf(uTag, sizeof(uTag), (uMode == PL_UNISON_FILL)
                              ? " · Fill" : " · %dx", uMode + 1);

        if (pitchMode == 5)
        {
            PL_ChordInfo ci {};
            char sym[32] = {};
            char chordBadge[128];
            ci.valid = ui.harmonyMask != 0 && ui.chordRootPc >= 0
                       && ui.chordRootPc <= 11;
            ci.held = ui.chordHeld;
            ci.rootPc = ui.chordRootPc;
            ci.bassPc = ui.chordBassPc;
            ci.quality = static_cast<PL_ChordQuality>(ui.chordQuality);
            ci.pcMask = ui.harmonyMask;
            if (ci.valid)
            {
                pl_chord_format_name(&ci, sym, sizeof(sym));
                std::snprintf(chordBadge, sizeof(chordBadge), "%s · %s%s%s",
                              sym,
                              (voicingName != nullptr) ? voicingName : "?",
                              ci.held ? " · HOLD" : "", uTag);
                badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f), chordBadge,
                      ci.held ? t.amber : t.emerald,
                      ac(ci.held ? t.amber : t.emerald, 0.14f),
                      ac(ci.held ? t.amber : t.emerald, 0.55f), 19.0f);
            }
            else
            {
                badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f),
                      "MIDI Chord · Play chord...", t.textMuted,
                      ac(t.textMuted, 0.10f), ac(t.textMuted, 0.45f), 19.0f);
            }
        }
        else if (pitchMode == PL_SRC_FIXED_STACK)
        {
            /* WP-99: Fixed Stack badge - voice count from the same Fill/
             * min(Slots, Max Voices) rule as the audio path. */
            int nAct = 0;
            bool allZero = true;
            int maxV = static_cast<int>(std::lround(
                static_cast<double>(host.vizParam(PL_PARAM_MAX_VOICES))));
            const bool fill = host.vizParam(PL_PARAM_STACK_FILL) > 0.5f;
            char stackBadge[64];
            if (maxV < 1) maxV = 1;
            if (maxV > PL_MAX_VOICES) maxV = PL_MAX_VOICES;
            for (int i = 0; i < PL_STACK_MAX_SLOTS; ++i)
            {
                const int st = static_cast<int>(std::lround(
                    static_cast<double>(
                        host.vizParam(PL_PARAM_STACK_SLOT_1 + i))));
                if (st <= PL_STACK_SLOT_OFF)
                    continue;
                ++nAct;
                if (st != 0)
                    allZero = false;
            }
            {
                const int nOut = (nAct == 0) ? 0
                    : (fill ? maxV : std::min(nAct, maxV));
                std::snprintf(stackBadge, sizeof(stackBadge),
                              (nAct > 0 && allZero)
                                  ? "Fixed Stack · Unison (%dv)"
                                  : "Fixed Stack · %dv",
                              nOut);
            }
            badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f), stackBadge,
                  (nAct > 0) ? t.emerald : t.textMuted,
                  ac((nAct > 0) ? t.emerald : t.textMuted, 0.14f),
                  ac((nAct > 0) ? t.emerald : t.textMuted, 0.55f), 19.0f);
        }
        else if (uMode > 0 && (pitchMode == 2 || pitchMode == 3))
        {
            /* WP-100: MIDI Mono/Poly mit aktivem Unison/ Voice Fill. */
            char uniBadge[48];
            if (uMode == PL_UNISON_FILL)
                std::snprintf(uniBadge, sizeof(uniBadge), "%s · Voice Fill",
                              (pitchMode == 2) ? "MIDI Mono" : "MIDI Poly");
            else
                std::snprintf(uniBadge, sizeof(uniBadge), "%s · Unison %dx",
                              (pitchMode == 2) ? "MIDI Mono" : "MIDI Poly",
                              uMode + 1);
            badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f), uniBadge, t.emerald,
                  ac(t.emerald, 0.14f), ac(t.emerald, 0.55f), 19.0f);
        }
        else if (ui.harmonyMask != 0)
        {
            const int keyIdx = static_cast<int>(
                host.vizParam(PL_PARAM_HARMONY_KEY) + 0.5f);
            const int scaleIdx = static_cast<int>(
                host.vizParam(PL_PARAM_HARMONY_SCALE) + 0.5f);
            const char* keyName = pl_params_choice_label(PL_PARAM_HARMONY_KEY,
                                                         keyIdx);
            const char* scaleName = pl_params_choice_label(
                PL_PARAM_HARMONY_SCALE, scaleIdx);
            char scaleBadge[112];
            std::snprintf(scaleBadge, sizeof(scaleBadge), "%s %s · %s%s",
                          (keyName != nullptr) ? keyName : "?",
                          (scaleName != nullptr) ? scaleName : "?",
                          (voicingName != nullptr) ? voicingName : "?", uTag);
            badge(dl, ImVec2(trr.x + 8.0f, trr.y + 8.0f), scaleBadge, t.emerald,
                  ac(t.emerald, 0.14f), ac(t.emerald, 0.55f), 19.0f);
        }
    }

    /* WP-109: octave grid from the shared continuous mapping; the left-margin
     * labels use the same thinning stride as the keyboard labels. */
    for (int note = 24; note <= 108; note += 12)
    {
        if (static_cast<float>(note) < viewLo - 0.5f
            || static_cast<float>(note) > viewHi + 0.5f)
            continue;
        const float y = midiValY(static_cast<float>(note));
        if (y < trr.y || y > trr.y + trr.h)
            continue;
        dl->AddLine(ImVec2(trr.x, y), ImVec2(trr.x + trr.w, y),
                    ac(t.border, 0.55f), 1.0f);
        if (((note / 12) % octLabelStride) != 0)
            continue;
        const float labelY = y - 5.5f;
        if (labelY < tlMin.y + 2.0f || labelY > tlMax.y - 10.0f)
            continue;
        char nm[8];
        noteName(note, nm, sizeof(nm));
        text(dl, ImVec2(tlMin.x + 4.0f, labelY), t.textMuted, nm, 9.0f,
             monoFont());
    }

    const float xStep = trr.w / 359.0f;

    const float traceTop = trr.y;
    const float traceBottom = trr.y + trr.h;
    dl->PushClipRect(ImVec2(trr.x, trr.y),
                     ImVec2(trr.x + trr.w, trr.y + trr.h), true);

    /* WP-91: Pitch Min/Max recognition bounds. Drawn first so every live
     * curve sits on top; regions outside the detector window are softly
     * dimmed. Only a hint, never an input target. */
    {
        const PitchBounds pb = computePitchBounds(
            host.vizParam(PL_PARAM_PITCH_MIN_HZ),
            host.vizParam(PL_PARAM_PITCH_MAX_HZ),
            static_cast<float>(a4 > 0.0 ? a4 : 440.0));
        const float yHi = midiValY(pb.maxMidi);   /* higher pitch -> smaller y */
        const float yLo = midiValY(pb.minMidi);
        const ImU32 dimCol = IM_COL32(0x00, 0x00, 0x00, 0x3A);
        if (yHi > traceTop)
        {
            const float y1 = std::min(yHi, traceBottom);
            if (y1 > traceTop)
                dl->AddRectFilled(ImVec2(trr.x, traceTop),
                                  ImVec2(trr.x + trr.w, y1), dimCol);
        }
        if (yLo < traceBottom)
        {
            const float y0 = std::max(yLo, traceTop);
            if (y0 < traceBottom)
                dl->AddRectFilled(ImVec2(trr.x, y0),
                                  ImVec2(trr.x + trr.w, traceBottom), dimCol);
        }
        auto boundary = [&](float y, const char* label, float dy) {
            if (y < traceTop || y > traceBottom)
                return;
            for (float x = trr.x; x < trr.x + trr.w; x += 14.0f)
                dl->AddLine(ImVec2(x, y),
                            ImVec2(std::min(x + 6.0f, trr.x + trr.w), y),
                            ac(t.textMuted, 0.50f), 1.0f);
            textRight(dl, ImVec2(trr.x + trr.w - 6.0f, y + dy),
                      t.textSecond, label, 9.0f, monoFont());
        };
        char loLabel[32], hiLabel[32];
        std::snprintf(loLabel, sizeof(loLabel), "Min %.0f Hz", pb.minHz);
        std::snprintf(hiLabel, sizeof(hiLabel), "Max %.0f Hz", pb.maxHz);
        boundary(yHi, hiLabel, -11.0f);   /* Max label above the line */
        boundary(yLo, loLabel, 3.0f);     /* Min label below the line */
    }

    /* Raw played MIDI keys as subtle amber steps (behind the live curves). */
    if (showPitchMidi_)
    {
        for (int k = 1; k < n; ++k)
        {
            const PitchSample& a = histAt(k);
            const PitchSample& b = histAt(k - 1);
            const float x0 = trr.x + trr.w - static_cast<float>(k) * xStep;
            const float x1 = x0 + xStep;
            for (int v = 0; v < 16; ++v)
            {
                if (a.midiNote[v] < 0 || b.midiNote[v] < 0)
                    continue;
                const float y = midiValY(static_cast<float>(a.midiNote[v]));
                if (y < traceTop - 2.0f || y > traceBottom + 2.0f)
                    continue;
                dl->AddLine(ImVec2(x0, y), ImVec2(x1, y), ac(t.amber, 0.45f),
                            1.3f);
            }
        }
    }

    /* In 2 trace (blue reference). */
    if (showPitchIn2_)
    {
        for (int k = 1; k < n; ++k)
        {
            const PitchSample& a = histAt(k);
            const PitchSample& b = histAt(k - 1);
            if (!a.refActive || !b.refActive || a.refF0 <= 0.0f || b.refF0 <= 0.0f)
                continue;
            const float y0 = midiY(a.refF0);
            const float y1 = midiY(b.refF0);
            /* Only skip when the whole segment is outside; otherwise the clip
             * rect cuts it exactly at the border crossing. */
            if ((y0 < traceTop - 2.0f && y1 < traceTop - 2.0f)
                || (y0 > traceBottom + 2.0f && y1 > traceBottom + 2.0f))
                continue;
            const float x0 = trr.x + trr.w - static_cast<float>(k) * xStep;
            const float x1 = x0 + xStep;
            dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), ac(t.blue, 0.85f), 1.6f);
        }
    }

    /* In 1 input f0 trace (cyan, brightness by confidence). */
    if (showPitchIn1_)
    {
        for (int k = 1; k < n; ++k)
        {
            const PitchSample& a = histAt(k);
            const PitchSample& b = histAt(k - 1);
            if (!a.voiced || !b.voiced || a.inF0 <= 0.0f || b.inF0 <= 0.0f)
                continue;
            const float y0 = midiY(a.inF0);
            const float y1 = midiY(b.inF0);
            if ((y0 < traceTop - 2.0f && y1 < traceTop - 2.0f)
                || (y0 > traceBottom + 2.0f && y1 > traceBottom + 2.0f))
                continue;
            const float conf = clampf(0.5f * (a.confidence + b.confidence), 0.0f, 1.0f);
            const float x0 = trr.x + trr.w - static_cast<float>(k) * xStep;
            const float x1 = x0 + xStep;
            dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1),
                        ac(t.cyan, 0.30f + 0.70f * conf), 2.2f);
        }
    }

    /* WP-114d: frozen source pitch as its own frost-coloured dashed track,
     * alongside the live mic line and the shifted output voices. */
    {
        const ImU32 frostCol = IM_COL32(148, 226, 255, 220);
        auto dashLine = [&](float xa, float xb, float y) {
            if (xb < xa)
                std::swap(xa, xb);
            const float dash = 5.0f;
            const float gap = 3.0f;
            for (float x = xa; x < xb; x += dash + gap)
            {
                const float xe = std::min(x + dash, xb);
                dl->AddLine(ImVec2(x, y), ImVec2(xe, y), frostCol, 1.8f);
            }
        };
        int k = 0;
        while (k < n)
        {
            const PitchSample& s = histAt(k);
            if (!s.freezeActive || s.freezeF0 <= 20.0f)
            {
                ++k;
                continue;
            }
            int kEnd = k;
            while (kEnd + 1 < n)
            {
                const PitchSample& sn = histAt(kEnd + 1);
                if (!sn.freezeActive || sn.freezeF0 <= 20.0f)
                    break;
                if (std::fabs(sn.freezeF0 - s.freezeF0) > s.freezeF0 * 0.002f)
                    break;
                ++kEnd;
            }
            const float xR = trr.x + trr.w - static_cast<float>(k) * xStep;
            const float xL = (kEnd == k)
                ? (xR - xStep)
                : (trr.x + trr.w - static_cast<float>(kEnd) * xStep);
            const float y = midiY(s.freezeF0);
            if (y >= traceTop - 2.0f && y <= traceBottom + 2.0f)
                dashLine(xL, xR, y);
            k = kEnd + 1;
        }
    }

    /* Live per-voice continuous output lines (Emerald/Mint/Teal family). */
    if (showPitchVoices_)
    {
        const ImU32 voicePal[6] = {
            t.emerald,
            mix(t.emerald, t.cyan, 0.40f),
            mix(t.emerald, t.blue, 0.30f),
            mix(t.emerald, IM_COL32(0xFB, 0xF0, 0x9B, 0xFF), 0.35f),
            mix(t.emerald, IM_COL32(0xA3, 0xE6, 0x35, 0xFF), 0.45f),
            mix(t.cyan, t.emerald, 0.55f)
        };
        for (int v = 0; v < 16; ++v)
        {
            const ImU32 col = ac(voicePal[v % 6], 0.92f);
            for (int k = 1; k < n; ++k)
            {
                const PitchSample& a = histAt(k);
                const PitchSample& b = histAt(k - 1);
                if (a.voiceOutMidi[v] < 0.0f || b.voiceOutMidi[v] < 0.0f)
                    continue;
                const float y0 = midiValY(a.voiceOutMidi[v]);
                const float y1 = midiValY(b.voiceOutMidi[v]);
                if ((y0 < traceTop - 2.0f && y1 < traceTop - 2.0f)
                    || (y0 > traceBottom + 2.0f && y1 > traceBottom + 2.0f))
                    continue;
                const float x0 = trr.x + trr.w - static_cast<float>(k) * xStep;
                const float x1 = x0 + xStep;
                dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), col, 1.8f);
            }
        }
    }

    /* WP-114d: compact right-edge FRZ <Note> tag for the active frozen source. */
    if (n > 0)
    {
        const PitchSample& newest = histAt(0);
        if (newest.freezeActive && newest.freezeF0 > 20.0f)
        {
            const int note = static_cast<int>(
                std::lround(hzToMidi(newest.freezeF0, a4)));
            char nm[8];
            noteName(note, nm, sizeof(nm));
            char tag[32];
            std::snprintf(tag, sizeof(tag), "FRZ %s", nm);
            const float tw = textWidth(tag, 10.5f, monoFont()) + 10.0f;
            const float y = midiY(newest.freezeF0);
            const float ty = clampf(y - 9.0f, trr.y + 2.0f,
                                    trr.y + trr.h - 20.0f);
            badge(dl, ImVec2(trr.x + trr.w - tw - 4.0f, ty), tag,
                  IM_COL32(176, 236, 255, 255),
                  IM_COL32(148, 226, 255, 44),
                  IM_COL32(148, 226, 255, 170), 18.0f);
        }
    }

    /* Beatbox hit marker (amber ticks at the bottom). */
    for (int k = 0; k < n; ++k)
    {
        const PitchSample& s = histAt(k);
        if (!s.percHit)
            continue;
        const float x = trr.x + trr.w - static_cast<float>(k) * xStep;
        dl->AddLine(ImVec2(x, trr.y + trr.h - 10.0f),
                    ImVec2(x, trr.y + trr.h), ac(t.amber, 0.75f), 1.5f);
    }

    dl->PopClipRect();

    /* Paket I.4b: 1:1 drag-to-scroll directly on the Piano-Roll timeline.
     * The keyboard (kbdMin..kbdMax) stays reserved for note auditioning and
     * the scrollbar (sbMin..sbMax) remains the direct grab handle. */
    ImGui::PushID("pitchTimelineDrag");
    ImGui::SetCursorScreenPos(tlMin);
    ImGui::InvisibleButton("##drag", ImVec2(tlMax.x - tlMin.x, h));
    if (ImGui::IsItemHovered() || ImGui::IsItemActive())
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    if (ImGui::IsItemActivated())
    {
        /* WP-109: manual dragging leaves Auto-Fit and locks onto the nearest
         * discrete step before the 1:1 scroll is applied. */
        if (pitchZoomMode_ == PitchZoomFit)
            disengagePitchFit();
        pitchDragStartY_ = io.MousePos.y;
        pitchDragStartLo_ = pitchViewLo_;
    }
    if (ImGui::IsItemActive())
    {
        const float span = pitchZoomSpanSemis(pitchZoomMode_);
        const float pxPerSemi = std::max(0.5f, trr.h / span);
        const float dSemis = (io.MousePos.y - pitchDragStartY_) / pxPerSemi;
        /* Touch-scroll: dragging DOWN pulls the pitch roll down, revealing
         * HIGHER notes. */
        pitchViewLo_ = clampf(pitchDragStartLo_ + dSemis, kPitchFullLo,
                              kPitchFullHi - span);
        pitchViewHi_ = pitchViewLo_ + span;
        syncPitchScrollFromView();
    }
    ImGui::PopID();

    /* Vertical scrollbar for the visible C1..C8 pitch window. */
    {
        const float trackH = h;
        const float sbSpan = std::max(1.0f, pitchViewHi_ - pitchViewLo_);
        const float thumbH = std::max(24.0f,
            trackH * (sbSpan / kPitchFullSpan));
        /* Paket I.4b: thumb at the TOP for high notes (pitchScroll_ == 1),
         * at the BOTTOM for low notes (pitchScroll_ == 0). */
        const float thumbY = sbMin.y
            + (trackH - thumbH) * (1.0f - clampf(pitchScroll_, 0.0f, 1.0f));
        panel(dl, sbMin, sbMax, t.bgInput, t.border, 3.0f, 1.0f);
        dl->AddRectFilled(ImVec2(sbMin.x + 2.0f, thumbY),
                          ImVec2(sbMax.x - 2.0f, thumbY + thumbH),
                          t.borderStrong, 3.0f);

        ImGui::PushID("pitchScrollbar");
        ImGui::SetCursorScreenPos(sbMin);
        ImGui::InvisibleButton("##track", ImVec2(sbW, trackH));
        if (ImGui::IsItemActivated() && pitchZoomMode_ == PitchZoomFit)
            disengagePitchFit();
        if (ImGui::IsItemActive())
        {
            if (pitchZoomMode_ == PitchZoomFit)
                disengagePitchFit();
            /* Fixed steps re-measure their own thumb: Fit may have switched
             * to a wider step on the very same frame. */
            const float stepSpan = pitchZoomSpanSemis(pitchZoomMode_);
            const float stepThumbH = std::max(24.0f,
                trackH * (stepSpan / kPitchFullSpan));
            if (trackH > stepThumbH + 0.5f)
            {
                const float rel = (io.MousePos.y - sbMin.y
                                   - stepThumbH * 0.5f)
                                / std::max(1.0f, trackH - stepThumbH);
                pitchScroll_ = clampf(1.0f - rel, 0.0f, 1.0f);
                applyPitchScrollToView();
            }
        }
        ImGui::PopID();
    }

}

} // namespace pldpf
