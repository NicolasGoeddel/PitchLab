/*
 * PitchLab - DPF Lab UI visualization: Engine X-Ray tab.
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

/* ------------------------------------------------------------------ */
/*                            Engine X-Ray                            */
/* ------------------------------------------------------------------ */
void DpfVizStage::drawXray(DpfVizHost& host, ImVec2 pos, ImVec2 size,
                           const PL_UiState& ui)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    /* The 40-band live view reuses the input spectrum; compute it here when
     * the user is on the X-Ray tab instead of the spectrum tab. */
    computeSpectra(host, ui);

    const float gap = 6.0f;
    const float w1 = size.x * 0.40f;
    const float w2 = size.x * 0.30f - gap;
    const float w3 = size.x - w1 - w2 - gap * 2.0f;
    ImVec2 c1(pos.x, pos.y);
    ImVec2 c2(pos.x + w1 + gap, pos.y);
    ImVec2 c3(pos.x + w1 + w2 + gap * 2.0f, pos.y);
    const ImVec2 sh(size.x, size.y);

    /* --- Voice pool. --- */
    panel(dl, c1, ImVec2(c1.x + w1, c1.y + sh.y), t.bgPanel, t.border, 3.0f, 1.0f);
    text(dl, ImVec2(c1.x + 12.0f, c1.y + 8.0f), t.text, "Voice Pool (16 Slots)",
         11.0f);
    {
        char sum[48];
        const int maxV = static_cast<int>(host.vizParam(PL_PARAM_MAX_VOICES) + 0.5f);
        std::snprintf(sum, sizeof(sum), "%d / %d active", ui.activeVoices, maxV);
        if (ui.voiceLimitOverflow > 0) {
            char over[48];
            float overW;
            std::snprintf(over, sizeof(over), " (+%d over limit!)", ui.voiceLimitOverflow);
            overW = textWidth(over, 10.5f, monoFont());
            textRight(dl, ImVec2(c1.x + w1 - 12.0f, c1.y + 8.0f), t.amber, over, 10.5f, monoFont());
            textRight(dl, ImVec2(c1.x + w1 - 12.0f - overW, c1.y + 8.0f), t.emerald, sum, 10.5f,
                      monoFont());
        }
        else {
            textRight(dl, ImVec2(c1.x + w1 - 12.0f, c1.y + 8.0f), t.emerald, sum, 10.5f,
                      monoFont());
        }
    }
    {
        const float gx = c1.x + 12.0f;
        const float gy = c1.y + 30.0f;
        const float cw = (w1 - 24.0f - 3.0f * 4.0f) / 4.0f;
        const float ch = (sh.y - 42.0f - 12.0f - 3.0f * 4.0f) / 4.0f;
        int minNote = 128, maxNote = -1;
        for (int v = 0; v < 16; ++v)
        {
            if (ui.voiceState[v] != 0 && ui.voiceNote[v] >= 0)
            {
                minNote = std::min(minNote, ui.voiceNote[v]);
                maxNote = std::max(maxNote, ui.voiceNote[v]);
            }
        }
        for (int v = 0; v < 16; ++v)
        {
            const int cx = v % 4, cy = v / 4;
            const ImVec2 p0(gx + cx * (cw + 4.0f), gy + cy * (ch + 4.0f));
            const ImVec2 p1(p0.x + cw, p0.y + ch);
            const bool on = ui.voiceState[v] != 0;
            dl->AddRectFilled(p0, p1, on ? t.bgElevated : t.bgInput, 2.0f);
            dl->AddRect(p0, p1, on ? ac(t.emerald, 0.55f) : t.border, 2.0f, 0, 1.0f);

            char nm[8] = "-";
            if (ui.voiceNote[v] >= 0)
                noteName(ui.voiceNote[v], nm, sizeof(nm));
            text(dl, ImVec2(p0.x + 4.0f, p0.y + 2.0f),
                 on ? t.emerald : t.textMuted, nm, 10.5f, monoFont());

            static const char* const states[5] =
                { "IDLE", "ACT", "REL", "STL", "PRM" };
            int st = ui.voiceState[v];
            if (st < 0 || st > 4) st = 0;
            text(dl, ImVec2(p0.x + 4.0f, p0.y + 14.0f),
                 on ? t.textSecond : t.textMuted, states[st], 8.5f, monoFont());

            if (on && ui.voiceNote[v] >= 0 && maxNote > minNote)
            {
                const float pan = static_cast<float>(ui.voiceNote[v] - minNote)
                                / static_cast<float>(maxNote - minNote);
                const float py = p1.y - 6.0f;
                dl->AddRectFilled(ImVec2(p0.x + 4.0f, py),
                                  ImVec2(p1.x - 4.0f, py + 2.0f), t.bgInput, 1.0f);
                const float px = p0.x + 4.0f + (p1.x - p0.x - 8.0f) * pan;
                dl->AddRectFilled(ImVec2(px - 1.5f, py - 1.0f),
                                  ImVec2(px + 1.5f, py + 3.0f), t.cyan);
            }
        }
    }

    /* --- Beatbox separation + 40-band live view. --- */
    panel(dl, c2, ImVec2(c2.x + w2, c2.y + sh.y), t.bgPanel, t.border, 3.0f, 1.0f);
    text(dl, ImVec2(c2.x + 12.0f, c2.y + 8.0f), t.text,
         "Beatbox & Spectrum", 11.0f);
    {
        const int bb = static_cast<int>(host.vizParam(PL_PARAM_BEATBOX_BYPASS) + 0.5f);
        const char* bbName = pl_params_choice_label(PL_PARAM_BEATBOX_BYPASS, bb);
        textRight(dl, ImVec2(c2.x + w2 - 12.0f, c2.y + 8.0f), t.amber,
                  (bbName != nullptr) ? bbName : "?", 10.5f, monoFont());
    }
    {
        char v[24];
        std::snprintf(v, sizeof(v), "%.1f dB", linearToDb(ui.bbHarmRms));
        drawMeterRow(dl, ImVec2(c2.x + 12.0f, c2.y + 30.0f), w2 - 24.0f,
                     "Harmonic RMS (-> Pitch)", v,
                     clampf((linearToDb(ui.bbHarmRms) + 60.0f) / 60.0f, 0.0f, 1.0f),
                     t.cyan);
        std::snprintf(v, sizeof(v), "%.1f dB", linearToDb(ui.bbPercRms));
        drawMeterRow(dl, ImVec2(c2.x + 12.0f, c2.y + 58.0f), w2 - 24.0f,
                     "Percussive RMS (-> Bypass)", v,
                     clampf((linearToDb(ui.bbPercRms) + 60.0f) / 60.0f, 0.0f, 1.0f),
                     t.amber);
    }
    {
        const float gx = c2.x + 12.0f;
        const float gy = c2.y + 92.0f;
        const float gw = w2 - 24.0f;
        const float gh = sh.y - 104.0f;
        if (gh > 30.0f)
        {
            dl->AddRectFilled(ImVec2(gx, gy), ImVec2(gx + gw, gy + gh),
                              IM_COL32(0x09, 0x0C, 0x11, 255), 2.0f);
            dl->AddRect(ImVec2(gx, gy), ImVec2(gx + gw, gy + gh), t.border,
                        2.0f, 0, 1.0f);
            text(dl, ImVec2(gx + 4.0f, gy + 2.0f), t.textMuted,
                 "40-Band Live Spectrum", 9.0f, monoFont());
            const int bands = 40;
            const float bw = gw / static_cast<float>(bands);
            for (int b = 0; b < bands; ++b)
            {
                const int bin0 = xrayBandBin0_[b];
                const int bin1 = xrayBandBin1_[b];
                float peak = kDbMin;
                for (int k = bin0; k <= bin1 && k < kBins; ++k)
                    peak = std::max(peak, specInSm_[k]);
                const float t01 = clampf((peak - kDbMin) / (kDbMax - kDbMin),
                                         0.0f, 1.0f);
                const float bh = (gh - 16.0f) * t01;
                dl->AddRectFilled(ImVec2(gx + b * bw + 1.0f, gy + gh - bh),
                                  ImVec2(gx + (b + 1) * bw - 1.0f, gy + gh - 2.0f),
                                  ac(t.cyan, 0.70f));
            }
        }
    }

    /* --- Protection & MIDI monitor. --- */
    panel(dl, c3, ImVec2(c3.x + w3, c3.y + sh.y), t.bgPanel, t.border, 3.0f, 1.0f);
    text(dl, ImVec2(c3.x + 12.0f, c3.y + 8.0f), t.text,
         "Protection & MIDI Monitor", 11.0f);
    {
        char txt[24];
        int note = ui.midiNote;
        char nm[8];
        noteName(note, nm, sizeof(nm));
        std::snprintf(txt, sizeof(txt), "MIDI Out: %s", nm);
        textRight(dl, ImVec2(c3.x + w3 - 12.0f, c3.y + 8.0f), t.cyan, txt, 10.5f,
                  monoFont());
    }
    {
        const float mx = c3.x + 12.0f;
        const float mw = w3 - 24.0f;
        char v[24];
        const float burstDb = linearToDb(ui.lpcBurstGain);
        std::snprintf(v, sizeof(v), "%.1f dB", burstDb);
        drawMeterRow(dl, ImVec2(mx, c3.y + 26.0f), mw, "LPC Attack Guard", v,
                     clampf(-burstDb / 30.0f, 0.0f, 1.0f), t.violet);
        const float agcDb = linearToDb(ui.agcGain);
        std::snprintf(v, sizeof(v), "%.1f dB", agcDb);
        drawMeterRow(dl, ImVec2(mx, c3.y + 50.0f), mw, "Auto AGC Gain", v,
                     clampf((agcDb + 24.0f) / 36.0f, 0.0f, 1.0f), t.emerald);
        const float peak = (host.vizTelemetry() != nullptr)
                           ? host.vizTelemetry()->getPeakOut() : 0.0f;
        std::snprintf(v, sizeof(v), "%s", (peak > 0.99f) ? "HIT" : "OK");
        drawMeterRow(dl, ImVec2(mx, c3.y + 74.0f), mw, "Peak Limiter (-0.3 dBFS)", v,
                     clampf(peak, 0.0f, 1.0f), t.rose);

        /* Transient bypass LED. */
        led(dl, ImVec2(mx + 5.0f, c3.y + 100.0f), 3.5f, t.amber,
            ui.transientBypassEnv > 1.0e-4f);
        text(dl, ImVec2(mx + 14.0f, c3.y + 94.0f), t.textSecond,
             "Transient Bypass active", 10.0f, uiFont());

        const float by = c3.y + 112.0f;
        std::snprintf(v, sizeof(v), "%d %%",
                      static_cast<int>(ui.modWheelIn * 100.0f + 0.5f));
        drawMeterRow(dl, ImVec2(mx, by), mw, "CC1 Mod Wheel", v,
                     clampf(ui.modWheelIn, 0.0f, 1.0f), t.cyan);
        std::snprintf(v, sizeof(v), "%d %%",
                      static_cast<int>(ui.aftertouchIn * 100.0f + 0.5f));
        drawMeterRow(dl, ImVec2(mx, by + 24.0f), mw, "Aftertouch (Ch/Poly)", v,
                     clampf(ui.aftertouchIn, 0.0f, 1.0f), t.amber);

        const bool tallXray = sh.y >= 210.0f;
        char pb[48];
        std::snprintf(pb, sizeof(pb), "Pitch Wheel: %+.2f", ui.pitchWheelIn);
        text(dl, ImVec2(mx, by + (tallXray ? 48.0f : 46.0f)), t.textSecond,
             pb, 10.0f, monoFont());
        if (tallXray)
        {
            textRight(dl, ImVec2(c3.x + w3 - 12.0f, by + 48.0f),
                      ui.sustainIn ? t.emerald : t.textMuted,
                      ui.sustainIn ? "CC64 Sustain: ON" : "CC64 Sustain: OFF",
                      10.0f, monoFont());
            led(dl, ImVec2(mx + 5.0f, by + 64.0f), 3.5f, t.rose,
                peak > 0.99f);
            text(dl, ImVec2(mx + 14.0f, by + 58.0f), t.textSecond,
                 "Limiter Ceiling", 10.0f, uiFont());
        }
        else
        {
            text(dl, ImVec2(mx, by + 62.0f),
                 ui.sustainIn ? t.emerald : t.textMuted,
                 ui.sustainIn ? "Sustain: ON" : "Sustain: OFF",
                 10.0f, monoFont());
        }
    }
}

} // namespace pldpf
