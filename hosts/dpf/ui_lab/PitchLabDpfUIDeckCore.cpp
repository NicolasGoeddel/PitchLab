/*
 * PitchLab - DPF Lab UI deck drawers: engine, formant, voices, MIDI
 *
 * WP-106: structural split of the former single-file UI implementation.
 * Behaviour, layout, widget IDs and persistence are unchanged.
 */
#include "PitchLabDpfUI.hpp"
#include "PitchLabDpfUIInternal.hpp"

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
#include "pl_mpe_out.h"
#include "pl_midi_types.h"
#include "pl_harmony.h"
#include "pl_multires.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"
#include "pl_poly_engine.h"

START_NAMESPACE_DISTRHO
using namespace pldpf;
using namespace pldpf::ui_detail;

void PitchLabDpfUI::drawDeckEngine(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;

    const float w1 = size.x * 0.36f;
    const float w2 = size.x - w1 - gap;
    const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);

    char latBadge[64];
    const double sr = vizSampleRate();
    const uint32_t lat = (plugin != nullptr) ? plugin->uiReportedLatency() : 0u;
    std::snprintf(latBadge, sizeof(latBadge), "%.1f ms (%u smp)",
                  (sr > 0.0) ? 1000.0 * static_cast<double>(lat) / sr : 0.0, lat);

    if (beginCard("##engL", pos, ImVec2(w1, size.y), "Pitch Engine",
                  t.cyan, latBadge, t.cyan))
    {
        const float cw = cardContentWidth();
        drawMotorCombo(cw);

        const char* desc = "Selects the pitch algorithm of the active voices.";
        switch (motor)
        {
        case 0: desc = "Phase Vocoder: STFT with cepstral formants. "
                       "Very clean, more latency with a larger FFT."; break;
        case 1: desc = "PSOLA: time domain, operates on periods. "
                       "Short latency, well suited for vocals."; break;
        case 2: desc = "Pitch-Sync FFT: window-synchronous to the fundamental. "
                       "The window length sets the latency."; break;
        case 3: desc = "WSOLA: waveform similarity in the time domain. "
                       "Robust, fixed short latency."; break;
        default: desc = "Multi-Res FFT: long low band plus short "
                        "high band with a live draggable split frequency."; break;
        }
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
        ImGui::TextColored(toVec4(t.textSecond), "%s", desc);
        ImGui::PopTextWrapPos();

        ImGui::Spacing();
        char lobeTxt[64];
        if (motor == 0 || motor == 4)
        {
            const int fftChoice = static_cast<int>(values[PL_PARAM_FFT_SIZE] + 0.5f);
            const int baseFft = 1024 << (fftChoice < 0 ? 0 : (fftChoice > 3 ? 3 : fftChoice));
            const int effFft = pl_poly_engine_effective_fft_size(baseFft, sr);
            int nActive = effFft;
            if (motor == 4)
            {
                const int sc = static_cast<int>(values[PL_PARAM_MULTIRES_SHORT_FFT] + 0.5f);
                nActive = pl_multires_resolve_short_fft(effFft, sc, sr);
            }
            const float lobe = 4.0f * static_cast<float>(sr)
                             / static_cast<float>(std::max(64, nActive));
            std::snprintf(lobeTxt, sizeof(lobeTxt), "Main-Lobe %.0f Hz", lobe);
        }
        else if (motor == 2)
            std::snprintf(lobeTxt, sizeof(lobeTxt), "Window %.0f ms",
                          values[PL_PARAM_PSYNC_WINDOW_MS]);
        else
            std::snprintf(lobeTxt, sizeof(lobeTxt), "Time-domain");
        ImGui::TextColored(toVec4(t.textMuted), "%s", lobeTxt);
        ImGui::TextColored(toVec4(t.textMuted),
                           "Crossfade swap: 15 ms click-free");
    }
    endCard();

    const char* motorName = choiceLabel(PL_PARAM_ENGINE_MOTOR);
    char paramTitle[96];
    std::snprintf(paramTitle, sizeof(paramTitle), "%s Parameters", motorName);
    if (beginCard("##engR", ImVec2(pos.x + w1 + gap, pos.y),
                  ImVec2(w2, size.y), paramTitle, t.cyan, nullptr, t.cyan))
    {
        const float cw = cardContentWidth();
        if (motor == 0 || motor == 4)
        {
            drawLabeledSegmented("FFT Size", PL_PARAM_FFT_SIZE, t.cyan, cw);
            drawLabeledSegmented("Oversampling", PL_PARAM_OVERSAMPLING, t.cyan, cw);

            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                const float labelW = clampf(cw * 0.48f, 150.0f, 230.0f);
                const float controlX = rowPos.x + labelW + 8.0f;
                const float controlW = std::max(60.0f, cw - labelW - 8.0f);
                const char* phaseLabel = "Phase-Lock";
                const float lr = 10.8f;
                text(dl, ImVec2(rowPos.x, rowPos.y + 7.0f), t.textSecond,
                     phaseLabel, lr);
                const float tw = textWidth(phaseLabel, lr);
                helpDotRich("##phaseHelp", ImVec2(rowPos.x + tw + 4.0f,
                                                  rowPos.y + 4.0f),
                            "Phase-Lock",
                            "Keeps the phases of the STFT synthesis "
                            "coherent between frames.",
                            "It removes the hollow, smeared texture that a "
                            "plain vocoder adds to sustained notes. It is "
                            "saved with the plugin state and is not a host "
                            "parameter, so the A/B null stays untouched.",
                            "Saved with plugin state · Not a host parameter "
                            "· Live Ctrl", t.cyan);
                const char* items[3] = { "Off", "Phase-Lock", "Region" };
                int cur = phaseLockMode_;
                if (segmented("##phase", ImVec2(controlX, rowPos.y),
                              ImVec2(controlW, 26.0f), items, 3,
                              &cur, t.cyan))
                {
                    setPhaseLockMode(cur);
                }
                ImGui::SetCursorScreenPos(ImVec2(rowPos.x,
                                                 rowPos.y + kRowPitch));
            }

            if (motor == 4)
            {
                drawLabeledSegmented("Multi-Res Short FFT",
                                     PL_PARAM_MULTIRES_SHORT_FFT, t.cyan, cw);
                if (ImGui::Button("Auto##mr", ImVec2(70.0f, 26.0f)))
                {
                    commitParamValue(PL_PARAM_FFT_SIZE, 2.0f);
                    commitParamValue(PL_PARAM_MULTIRES_SHORT_FFT, 0.0f);
                    commitParamValue(PL_PARAM_MULTIRES_SPLIT_HZ, 1400.0f);
                }
                drawLabeledSlider("Multi-Res Split", PL_PARAM_MULTIRES_SPLIT_HZ,
                                  t.cyan, cw, "%.0f Hz");
            }
        }
        else if (motor == 2)
        {
            drawLabeledSlider("Pitch-Sync Window", PL_PARAM_PSYNC_WINDOW_MS,
                              t.cyan, cw, "%.0f ms");
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
            ImGui::TextColored(toVec4(t.textSecond),
                "The fixed latency follows directly from the window length "
                "(default 40 ms ~ 65.4 ms @ 48 kHz). There is no "
                "STFT bin overlap.");
            ImGui::PopTextWrapPos();
        }
        else
        {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
            ImGui::TextColored(toVec4(t.textSecond),
                "Time-domain engine: works directly on periods or waveform "
                "segments and needs no FFT parameters.");
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            char period[48];
            const double f0 = haveUi_ ? ui_.f0 : 0.0;
            std::snprintf(period, sizeof(period), "Current period: %.1f ms",
                          (f0 > 1.0) ? (1000.0 / f0) : 0.0);
            ImGui::TextColored(toVec4(t.emerald), "%s", period);
            ImGui::TextColored(toVec4(t.textMuted),
                haveUi_ && ui_.voiced ? "Transient Bypass: ready"
                                      : "Transient Bypass: waiting for tonal input");
        }
    }
    endCard();
    return;
}

void PitchLabDpfUI::drawDeckFormant(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;
    const float w1 = (size.x - gap) * 0.5f;
    const float w2 = size.x - w1 - gap;
    const ImVec2 p2(pos.x + w1 + gap, pos.y);

    const int motor = static_cast<int>(
        values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
    if (beginCard("##fmA", pos, ImVec2(w1, size.y), "Formant Stage", t.violet,
                  (motor == 0) ? "Cepstrum" : "Shared LPC / NN", t.violet))
    {
        const float cw = cardContentWidth();
        drawLabeledSegmented("Formant Mode", PL_PARAM_FORMANT_MODE, t.violet, cw);
        drawLabeledCombo("Formant Model", PL_PARAM_FORMANT_MODEL, t.violet, cw);
        {
            const int fMode = static_cast<int>(
                values[PL_PARAM_FORMANT_MODE] + 0.5f);
            const int fModel = static_cast<int>(
                values[PL_PARAM_FORMANT_MODEL] + 0.5f);
            const PL_ParamDesc* fmDesc = pl_params_at(PL_PARAM_FORMANT_MODEL);
            const int cepsIdx = (fmDesc != nullptr && fmDesc->nChoices > 1)
                                    ? (fmDesc->nChoices - 1) : -1;
            const bool isNn = (fModel > 0 && fModel != cepsIdx);
            if (motor != 0 && fMode == 1 && isNn
                && vizSampleRate() > 54000.0) {
                ImGui::TextColored(ImVec4(0.90f, 0.66f, 0.25f, 1.0f), "%s",
                    "NN models require <= 48 kHz (using Cepstrum LPC)");
            }
        }
        drawLabeledSlider("Formant Shift", PL_PARAM_FORMANT_SHIFT, t.violet,
                          cw, "%.0f %%");
        drawLabeledSlider("Formant Depth", PL_PARAM_FORMANT_MIX, t.violet,
                          cw, "%.0f %%");
        drawLabeledSlider("LPC Order", PL_PARAM_LPC_ORDER, t.violet, cw);
        drawParamControl(PL_PARAM_FORMANT_LOOKAHEAD, t.violet, cw);
        {
            const bool lookOn = values[PL_PARAM_FORMANT_LOOKAHEAD] > 0.5f;
            ImGui::Spacing();
            ImGui::TextColored(toVec4(t.textMuted), "%s",
                (lookOn && motor != 0) ? "+6.7 ms centered LPC lookahead"
                                       : "0 ms extra latency");
        }
    }
    endCard();

    const int bb = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
    char bbadge[32];
    const double addMs = (bb > 0) ? (1000.0
        * pl_beatbox_sep_nominal_latency(vizSampleRate()) / vizSampleRate()) : 0.0;
    std::snprintf(bbadge, sizeof(bbadge), "%.1f ms", addMs);
    if (beginCard("##bbA", p2, ImVec2(w2, size.y),
                  "Pre-Stage: Beatbox / Stem Separation", t.amber,
                  bbadge, t.amber))
    {
        const float cw = cardContentWidth();
        drawLabeledCombo("Beatbox Bypass", PL_PARAM_BEATBOX_BYPASS, t.amber, cw);
        ImGui::Spacing();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
        ImGui::TextColored(toVec4(t.textSecond),
            "Splits kicks, snares and hi-hats off before LPC and pitch "
            "engine and mixes them back post-mix time-aligned at +0 dB.\n\n"
            "Off: 0 ms extra latency, 0 %% CPU (classic transient bypass "
            "active).\nDSP / NN: +21.3 ms @ 48 kHz; DSP <-> NN switches "
            "live without a swap.");
        ImGui::PopTextWrapPos();
    }
    endCard();
    return;
}

void PitchLabDpfUI::drawDeckVoices(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;
    const float w1 = (size.x - gap) * 0.5f;
    const float w2 = size.x - w1 - gap;
    const ImVec2 p2(pos.x + w1 + gap, pos.y);

    if (beginCard("##vmA", pos, ImVec2(w1, size.y), "Pitch Control & Glide",
                  t.emerald, nullptr, t.emerald))
    {
        const float cw = cardContentWidth();
        /* WP-118: acht Zeilen muessen auch im kompakten 760x640-Deck ohne
         * Clipping/Scrollbar passen -> etwas engerer Zeilenabstand, wie
         * Humanize/Vocal Character. */
        rowPitchOverride_ = (size.y < 250.0f) ? 20.0f : 23.0f;
        drawParamControl(PL_PARAM_PITCH_SOURCE, t.emerald, cw);

        /* WP-118: MIDI Tracking ist eine reine 2-Wege-Wahl
         * (Target Note | Fixed Root) und passt in jeder Kartenbreite. */
        drawLabeledSegmented("MIDI Tracking", PL_PARAM_PITCH_REFERENCE,
                             t.emerald, cw);

        drawLabeledSlider("Root Note", PL_PARAM_FIXED_REFERENCE_NOTE,
                          t.emerald, cw, "%.0f");
        /* WP-118: Unified Pitch Snap/Pull (jetzt in Voices & Mix). */
        drawLabeledSlider("Pitch Snap", PL_PARAM_HARMONY_TRACK,
                          t.emerald, cw, "%.0f %%");
        drawLabeledSlider("Pitch Pull", PL_PARAM_HARMONY_PULL_SEC,
                          t.emerald, cw, "%.2f s");
        drawLabeledSlider("Pitch Offset", PL_PARAM_PITCH_SEMITONES,
                          t.cyan, cw, "%+.2f st");
        drawLabeledSlider("Glide", PL_PARAM_GLIDE_MS, t.emerald, cw, "%.0f ms");
        /* WP-92/WP-100c: Portamento als stufenloser ms-Slider. */
        drawLabeledSlider("Portamento", PL_PARAM_PORTAMENTO_MODE,
                          t.emerald, cw);
        rowPitchOverride_ = 0.0f;
    }
    endCard();

    /* WP-100: Badge zeigt den aktiven Unison-Zustand des Pitch-Modus. */
    const int uniMode =
        static_cast<int>(values[PL_PARAM_VOICE_UNISON] + 0.5f);
    const int uniSrc =
        static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
    const int maxV = static_cast<int>(values[PL_PARAM_MAX_VOICES] + 0.5f);
    const bool overflowWarn = (uniSrc == PL_SRC_MIDI_POLY && haveUi_ && ui_.voiceLimitOverflow > 0);
    char uniBadge[48];
    const char* uniBadgeText = "Latency-compensated Dry";
    ImU32 uniBadgeCol = t.emerald;
    if (overflowWarn) {
        const int held = std::max(ui_.midiInHeldVoices, maxV + ui_.voiceLimitOverflow);
        std::snprintf(uniBadge, sizeof(uniBadge), "Max Voices %d < %d!", maxV, held);
        uniBadgeText = uniBadge;
        uniBadgeCol = t.amber;
    }
    else if (uniMode > 0 && uniSrc == PL_SRC_FIXED_STACK)
        uniBadgeText = "Fixed Stack uses Stack Fill";
    else if (uniMode > 0 && uniSrc >= 2 && uniSrc <= 5)
    {
        std::snprintf(uniBadge, sizeof(uniBadge), (uniMode == PL_UNISON_FILL)
                          ? "Voice Fill" : "Unison %dx", uniMode + 1);
        uniBadgeText = uniBadge;
    }

    if (beginCard("##vmB", p2, ImVec2(w2, size.y), "Voice Pool & Stereo Mix", uniBadgeCol,
                  uniBadgeText, uniBadgeCol))
    {
        const float cw = cardContentWidth();
        drawLabeledSlider("Max Voices", PL_PARAM_MAX_VOICES, t.emerald, cw);
        /* WP-100: Voice Unison als kompaktes 5-Wege-Segment. */
        {
            static const char* const shortUnison[5] =
                { "1x", "2x", "3x", "4x", "Fill" };
            drawLabeledSegmented("Voice Unison", PL_PARAM_VOICE_UNISON,
                                 t.emerald, cw, shortUnison, 5);
        }
        drawParamControl(PL_PARAM_VOICE_MIX, t.emerald, cw);
        drawLabeledSlider("Stereo Spread", PL_PARAM_SPREAD, t.emerald, cw,
                          "%.1f %%");
        drawLabeledSlider("Dry/Wet", PL_PARAM_DRY_WET, t.emerald, cw, "%.1f %%");
        /* WP-92: Choir Tone (nur Wet-Bus, 0 ms Extra-Latenz). */
        drawLabeledSlider("Choir Bass", PL_PARAM_CHOIR_BASS_DB, t.emerald,
                          cw, "%+.1f dB");
        drawLabeledSlider("Choir Air", PL_PARAM_CHOIR_AIR_DB, t.emerald,
                          cw, "%+.1f dB");
        if (overflowWarn) {
            const int held = std::max(ui_.midiInHeldVoices, maxV + ui_.voiceLimitOverflow);
            ImGui::TextColored(toVec4(t.amber),
                               "Voice limit exceeded (%d held / %d max) — increase Max Voices",
                               held, maxV);
        }
    }
    endCard();
    return;
}

void PitchLabDpfUI::drawDeckMidi(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;
    const float w1 = (size.x - gap) * 0.5f;
    const float w2 = size.x - w1 - gap;
    const ImVec2 p2(pos.x + w1 + gap, pos.y);

    const bool clapExpr = (plugin != nullptr && plugin->clapNativePolyExpr());
    const char* inBadge = "CC1 · CC64 · PB · AT";
    ImU32 inBadgeCol = t.cyan;
    if (clapExpr) {
        inBadge = "CLAP 16v In";
        inBadgeCol = t.emerald;
    }
    else if (haveUi_ && ui_.mpeInZoneActive != 0) {
        inBadge = "MPE In";
        inBadgeCol = t.cyan;
    }
    if (beginCard("##miA", pos, ImVec2(w1, size.y), "MIDI-In Expression", t.cyan, inBadge,
                  inBadgeCol))
    {
        const float cw = cardContentWidth();
        /* WP-87b: seven compact rows must fit the compact 760x640 deck
         * without a scrollbar (like Pitch Control & Glide's 8 rows). */
        rowPitchOverride_ = (size.y < 250.0f) ? 20.0f : 0.0f;
        drawLabeledSlider("Pitch Wheel Range", PL_PARAM_PITCH_WHEEL_RANGE,
                          t.cyan, cw, "%.0f st");
        drawLabeledSlider("Velocity Depth", PL_PARAM_VELOCITY_DEPTH,
                          t.cyan, cw, "%.0f %%");
        drawLabeledSlider("Mod Depth", PL_PARAM_MOD_DEPTH_CENTS, t.cyan,
                          cw, "%.0f ct");
        drawParamControl(PL_PARAM_AFTERTOUCH_MODE, t.cyan, cw);
        /* WP-114: CC64 routing and optional dedicated Freeze MIDI CC. */
        drawParamControl(PL_PARAM_SUSTAIN_MODE, t.cyan, cw);
        drawLabeledSlider("Freeze MIDI CC", PL_PARAM_FREEZE_MIDI_CC,
                          t.cyan, cw);
        /* WP-87b: incoming MPE / CLAP note-expression mode. */
        drawParamControl(PL_PARAM_MPE_IN_MODE, t.cyan, cw);
        rowPitchOverride_ = 0.0f;
    }
    endCard();

    const int midiOutMode = static_cast<int>(values[PL_PARAM_MIDI_OUT_MODE] + 0.5f);
    const char* midiBadge = "Ch 1 Mono";
    ImU32 midiBadgeColor = t.emerald;
    if (midiOutMode == PL_MIDI_OUT_MODE_VOICES_MIDI) {
        midiBadge = "Ch 1 Poly (16v)";
    }
    else if (midiOutMode == PL_MIDI_OUT_MODE_VOICES_MPE) {
        if (clapExpr) {
            midiBadge = "CLAP 16v Expr";
        }
        else if (haveUi_ && ui_.midiOutClippedVoices > 0) {
            midiBadge = "MPE 15/16!";
            midiBadgeColor = t.amber;
        }
        else {
            midiBadge = "MPE Ch 2-16";
        }
    }

    if (beginCard("##miB", p2, ImVec2(w2, size.y), "MIDI-Out (Audio -> MIDI)", midiBadgeColor,
                  midiBadge, midiBadgeColor))
    {
        const float cw = cardContentWidth();
        rowPitchOverride_ = (size.y < 230.0f) ? 20.0f : 0.0f;
        drawParamControl(PL_PARAM_MIDI_OUT_ENABLED, t.emerald, cw);
        drawParamControl(PL_PARAM_MIDI_OUT_MODE, t.emerald, cw);
        if (midiOutMode == PL_MIDI_OUT_MODE_VOICES_MPE)
            drawLabeledSlider("MPE Out Bend", PL_PARAM_MPE_OUT_BEND_RANGE, t.emerald, cw,
                              "%.0f st");
        else
            drawLabeledSlider("MIDI Out Bend", PL_PARAM_BEND_RANGE, t.emerald, cw, "%.0f st");
        drawLabeledSlider("Velocity Floor", PL_PARAM_VELOCITY_FLOOR,
                          t.emerald, cw, "%.1f dBFS");
        drawLabeledSlider("Velocity Ceiling", PL_PARAM_VELOCITY_CEILING,
                          t.emerald, cw, "%.1f dBFS");
        rowPitchOverride_ = 0.0f;
        if (values[PL_PARAM_MIDI_OUT_ENABLED] > 0.5f &&
            midiOutMode == PL_MIDI_OUT_MODE_VOICES_MPE && !clapExpr)
        {
            if (haveUi_ && ui_.midiOutClippedVoices > 0) {
                ImGui::TextColored(toVec4(t.amber),
                                   "MPE limit: 15 voices (Ch 2-16) — upper voice clipped");
            }
            else if (static_cast<int>(values[PL_PARAM_MAX_VOICES] + 0.5f) > 15) {
                ImGui::TextColored(
                    toVec4(t.textMuted),
                    "MPE Lower Zone supports 15 voices (Ch 2-16); voice 16 clips when active");
            }
        }
    }
    endCard();
    return;
}

END_NAMESPACE_DISTRHO
