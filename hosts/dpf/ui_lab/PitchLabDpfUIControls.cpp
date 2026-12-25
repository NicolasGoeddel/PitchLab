/*
 * PitchLab - DPF Lab UI controls: cards and parameter widgets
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
#include "pl_midi_types.h"
#include "pl_freeze.h"
#include "pl_harmony.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"

START_NAMESPACE_DISTRHO
using namespace pldpf;
using namespace pldpf::ui_detail;

bool isOneOf(int v, int a, int b) { return v == a || v == b; }namespace {


/* Parses a MIDI note name such as C4, F#3 or Bb2 (case-insensitive). */
bool parseNoteNameToMidi(const char* text, int* outMidi)
{
    if (text == nullptr || outMidi == nullptr)
        return false;
    while (*text == ' ' || *text == '\t')
        ++text;
    const int letter = std::tolower(static_cast<unsigned char>(*text));
    int semi;
    switch (letter)
    {
    case 'c': semi = 0;  break;
    case 'd': semi = 2;  break;
    case 'e': semi = 4;  break;
    case 'f': semi = 5;  break;
    case 'g': semi = 7;  break;
    case 'a': semi = 9;  break;
    case 'b': semi = 11; break;
    default: return false;
    }
    ++text;
    if (*text == '#')
    {
        ++semi;
        ++text;
    }
    else if (*text == 'b'
             && (std::isdigit(static_cast<unsigned char>(text[1]))
                 || text[1] == '-' || text[1] == ' ' || text[1] == '\0'))
    {
        /* Only a 'b' followed by the octave is a flat. */
        --semi;
        ++text;
    }
    while (*text == ' ')
        ++text;
    if (!std::isdigit(static_cast<unsigned char>(*text)) && *text != '-')
        return false;
    char* end = nullptr;
    const long octave = std::strtol(text, &end, 10);
    if (end == text)
        return false;
    const int midi = (static_cast<int>(octave) + 1) * 12 + semi;
    if (midi < 0 || midi > 127)
        return false;
    *outMidi = midi;
    return true;
}

} // namespace

bool PitchLabDpfUI::paramEnabled(int index) const
{
    const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
    const int source = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
    const int ref = static_cast<int>(values[PL_PARAM_PITCH_REFERENCE] + 0.5f);
    const int fMode = static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
    const int midiOut = values[PL_PARAM_MIDI_OUT_ENABLED] > 0.5f ? 1 : 0;

    switch (index)
    {
    case PL_PARAM_FFT_SIZE:
    case PL_PARAM_OVERSAMPLING:
        return isOneOf(motor, 0, 4);
    case PL_PARAM_PSYNC_WINDOW_MS:
        return motor == 2;
    case PL_PARAM_MULTIRES_SHORT_FFT:
    case PL_PARAM_MULTIRES_SPLIT_HZ:
        return motor == 4;
    case PL_PARAM_FORMANT_MODEL:
        return fMode == 1 && motor != 0;
    case PL_PARAM_FORMANT_SHIFT:
        return fMode == 1; /* Only when Formant = Preserve */
    case PL_PARAM_FORMANT_MIX:
        return fMode != 0;
    case PL_PARAM_VOICE_CHARACTER:
        /* WP-113: active in Formant Preserve and Flat (Remove) on all five
         * engines (including Phase Vocoder); disabled only with Formant = Off. */
        return fMode != 0;
    case PL_PARAM_FORMANT_LOOKAHEAD:
        /* WP-111: active on all four LPC motors when Formant Preserve/Flat. */
        return fMode != 0 && motor != 0;
    case PL_PARAM_LPC_ORDER:
    {
        const int fModel = static_cast<int>(values[PL_PARAM_FORMANT_MODEL] + 0.5f);
        const PL_ParamDesc* fmDesc = pl_params_at(PL_PARAM_FORMANT_MODEL);
        const int cepsIdx = (fmDesc != nullptr && fmDesc->nChoices > 1)
                                ? (fmDesc->nChoices - 1) : -1;
        const bool isNn = (fModel > 0 && fModel != cepsIdx);
        if (fMode == 0 || motor == 0)
            return false;
        if (fMode == 1 && isNn && vizSampleRate() <= 54000.0)
            return false; /* Locked to 64 while an NN formant model is active. */
        return true;
    }
    case PL_PARAM_PITCH_REFERENCE:
        return isOneOf(source, 2, 3);
    case PL_PARAM_HARMONY_TRACK:
    case PL_PARAM_HARMONY_PULL_SEC:
        /* WP-118: unified in Scale / MIDI Chord sowie MIDI Mono/Poly
         * (Target Note). */
        return isOneOf(source, PL_SRC_HARMONY_SCALE, PL_SRC_HARMONY_CHORD)
            || (isOneOf(source, 2, 3) && ref == PL_REF_SNAP_TO_NOTE);
    case PL_PARAM_DETECTOR_SYNC_MS:
        return static_cast<int>(values[PL_PARAM_DETECTOR_SYNC_MODE] + 0.5f)
               == PL_POLY_SYNC_MANUAL;
    case PL_PARAM_FIXED_REFERENCE_NOTE:
        return isOneOf(source, 2, 3) && ref == PL_REF_FIXED_A4;
    case PL_PARAM_MAX_VOICES:
    case PL_PARAM_SPREAD:
        return isOneOf(source, 3, 4)
            || isOneOf(source, 5, PL_SRC_FIXED_STACK);
    case PL_PARAM_VOICE_UNISON:
        /* WP-100: nur in den vier Modi mit Poly-Stimmen (MIDI Mono 2,
         * MIDI Poly 3, Scale 4, MIDI Chord 5); Fixed Stack behaelt seinen
         * eigenen Fill-Schalter. */
        return source >= 2 && source <= 5;
    case PL_PARAM_VELOCITY_DEPTH:
        return isOneOf(source, 2, 3);
    case PL_PARAM_BEND_RANGE:
    case PL_PARAM_VELOCITY_FLOOR:
    case PL_PARAM_VELOCITY_CEILING:
        return midiOut != 0;
    default:
        return true;
    }
}

const char* PitchLabDpfUI::choiceLabel(int index) const
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return "-";
    const int cur = static_cast<int>(values[index] + 0.5f);
    const char* s = pl_params_choice_label(static_cast<PL_ParamId>(index), cur);
    return (s != nullptr) ? s : "-";
}

// ---------------------------------------------------------------------------
// Modals
// ---------------------------------------------------------------------------
void PitchLabDpfUI::paramValueText(int index, char* out, std::size_t n) const
{
    if (out == nullptr || n == 0)
        return;
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
    {
        std::snprintf(out, n, "-");
        return;
    }
    if (d->type == PL_PARAM_CHOICE)
        std::snprintf(out, n, "%s", choiceLabel(index));
    else if (d->type == PL_PARAM_BOOL)
        std::snprintf(out, n, "%s", values[index] > 0.5f ? "On" : "Off");
    else if (d->type == PL_PARAM_INT)
    {
        const int v = static_cast<int>(std::lround(values[index]));
        if (index == PL_PARAM_FIXED_REFERENCE_NOTE)
        {
            char nm[8];
            noteName(v, nm, sizeof(nm));
            std::snprintf(out, n, "%s (%d)", nm, v);
        }
        else if (index == PL_PARAM_PORTAMENTO_MODE)
        {
            if (v <= -1)
                std::snprintf(out, n, "Off");
            else if (v == 0)
                std::snprintf(out, n, "Overlap (0 ms)");
            else if (v <= 500)
                std::snprintf(out, n, "Legato %d ms", v);
            else
                std::snprintf(out, n, "Always");
        }
        else if (index == PL_PARAM_FREEZE_MIDI_CC)
        {
            if (v <= 0)
                std::snprintf(out, n, "Off");
            else
                std::snprintf(out, n, "CC %d", v);
        }
        else
            std::snprintf(out, n, "%d", v);
    }
    else if (index == PL_PARAM_HUMANIZE_RETRIGGER_MS)
    {
        if (values[index] < 0.5f)
            std::snprintf(out, n, "Off");
        else
            std::snprintf(out, n, "%.0f ms", values[index]);
    }
    else if (index == PL_PARAM_VOICE_CHARACTER)
    {
        if (values[index] < 0.5f)
            std::snprintf(out, n, "Off");
        else
            std::snprintf(out, n, "%.0f %%", values[index]);
    }
    else if (index == PL_PARAM_FREEZE_XFADE_PCT)
        std::snprintf(out, n, "%.0f %%", values[index]);
    else if (d->unit != nullptr && d->unit[0] != '\0')
        std::snprintf(out, n, "%.2f %s", values[index], d->unit);
    else
        std::snprintf(out, n, "%.2f", values[index]);
}

const char* PitchLabDpfUI::paramContextHint(int index) const
{
    switch (index)
    {
    case PL_PARAM_FFT_SIZE:
    case PL_PARAM_OVERSAMPLING:
        return "Only with Phase Vocoder / Multi-Res FFT";
    case PL_PARAM_PSYNC_WINDOW_MS:
        return "Only with Pitch-Sync FFT";
    case PL_PARAM_MULTIRES_SHORT_FFT:
    case PL_PARAM_MULTIRES_SPLIT_HZ:
        return "Only with Multi-Res FFT";
    case PL_PARAM_FORMANT_MODEL:
        return "Only when Formant = Preserve (non-vocoder)";
    case PL_PARAM_FORMANT_SHIFT:
        return "Only when Formant = Preserve";
    case PL_PARAM_FORMANT_MIX:
    case PL_PARAM_LPC_ORDER:
    case PL_PARAM_VOICE_CHARACTER:
        return "Only when Formant != Off";
    case PL_PARAM_FORMANT_LOOKAHEAD:
        return "Only when Formant != Off (non-vocoder)";
    case PL_PARAM_PITCH_REFERENCE:
        return "Only in MIDI Mono / MIDI Poly";
    case PL_PARAM_HARMONY_TRACK:
    case PL_PARAM_HARMONY_PULL_SEC:
        return "Only in Scale, MIDI Chord, or MIDI Mono/Poly (Target Note)";
    case PL_PARAM_FIXED_REFERENCE_NOTE:
        return "Only when MIDI Tracking = Fixed Root";
    case PL_PARAM_MAX_VOICES:
    case PL_PARAM_SPREAD:
        return "Only in MIDI Poly / Scale / MIDI Chord / Fixed Stack";
    case PL_PARAM_VOICE_UNISON:
        return "Only in MIDI Poly / MIDI Mono / Scale / MIDI Chord";
    case PL_PARAM_STACK_SLOT_1:
    case PL_PARAM_STACK_SLOT_2:
    case PL_PARAM_STACK_SLOT_3:
    case PL_PARAM_STACK_SLOT_4:
    case PL_PARAM_STACK_SLOT_5:
    case PL_PARAM_STACK_SLOT_6:
    case PL_PARAM_STACK_SLOT_7:
    case PL_PARAM_STACK_SLOT_8:
    case PL_PARAM_STACK_FILL:
        return "Only in Fixed Stack (Harmony deck)";
    case PL_PARAM_PORTAMENTO_MODE:
        return "Only when Glide > 0 ms";
    case PL_PARAM_CHOIR_BASS_DB:
    case PL_PARAM_CHOIR_AIR_DB:
        return "Wet bus only - dry stays untouched";
    case PL_PARAM_DETECTOR_SYNC_MODE:
        return "Auto disables in Free / Fixed Root and on slow motors";
    case PL_PARAM_DETECTOR_SYNC_MS:
        return "Only when Detector Sync = Manual";
    case PL_PARAM_FREEZE_ACTIVE:
    case PL_PARAM_FREEZE_MODE:
    case PL_PARAM_FREEZE_PITCH_FOLLOW:
    case PL_PARAM_FREEZE_XFADE_PCT:
    case PL_PARAM_FREEZE_AUTO_LEVEL:
        return "0 ms extra latency; Dry stays live";
    case PL_PARAM_SUSTAIN_MODE:
        return "CC64 role: hold notes or control Freeze";
    case PL_PARAM_FREEZE_MIDI_CC:
        return "0 = Off; CC1/64/120/123 keep dedicated roles";
    case PL_PARAM_ENV_ATTACK_MS:
    case PL_PARAM_ENV_DECAY_MS:
    case PL_PARAM_ENV_SUSTAIN_PCT:
    case PL_PARAM_ENV_RELEASE_MS:
        return "Shapes MIDI notes only (MIDI Mono / MIDI Poly)";
    case PL_PARAM_WET_ATTACK_SWELL_MS:
        return "0 ms extra latency; active in detector-tracked modes";
    case PL_PARAM_REF_PITCH_DETECTOR:
    case PL_PARAM_REF_DETECTION_PROFILE:
    case PL_PARAM_REF_PITCH_MIN_HZ:
    case PL_PARAM_REF_PITCH_MAX_HZ:
    case PL_PARAM_REF_LEVEL_GATE_DB:
        return "Only active in Sidechain mode";
    case PL_PARAM_VELOCITY_DEPTH:
        return "Only in MIDI Mono / MIDI Poly";
    case PL_PARAM_BEND_RANGE:
    case PL_PARAM_VELOCITY_FLOOR:
    case PL_PARAM_VELOCITY_CEILING:
        return "Only when MIDI Out = On";
    default:
        return "Always active";
    }
}

// ---------------------------------------------------------------------------
// Parameter widgets
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawParamLabel(int index, ImVec2 rowPos, float labelWidth)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return;
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float labelSize = (labelWidth < 180.0f) ? 9.3f : 10.8f;
    /* Paket I.4: the old [SWAP] badge is gone; the info lives in the rich '?'
     * popover, so every label gets the full row width. */
    const float reserve = 24.0f;
    const float labelClip = std::max(40.0f, labelWidth - reserve);
    const float tw = std::min(textWidth(d->label, labelSize), labelClip);

    dl->PushClipRect(rowPos, ImVec2(rowPos.x + labelClip, rowPos.y + 30.0f), true);
    text(dl, ImVec2(rowPos.x, rowPos.y + 7.0f), t.textSecond, d->label, labelSize);
    dl->PopClipRect();

    char id[32];
    std::snprintf(id, sizeof(id), "##ph%d", index);
    const RichHelpText rich = paramHelpText(index);
    char meta[192];
    buildParamMeta(index, isStructural(index), meta, sizeof(meta));
    helpDotRich(id, ImVec2(rowPos.x + tw + 4.0f, rowPos.y + 4.0f),
                d->label, rich.summary, rich.detail, meta, t.cyan);
}

void PitchLabDpfUI::drawLabeledSlider(const char* label, int index, ImU32 color,
                                      float width, const char* fmt)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return;
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool en = paramEnabled(index);
    /* Paket I.4: when an NN formant model is active the LPC order is locked
     * to 64. */
    const int fmtMode = static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
    const int fmtModel = static_cast<int>(values[PL_PARAM_FORMANT_MODEL] + 0.5f);
    const PL_ParamDesc* fmDesc = pl_params_at(PL_PARAM_FORMANT_MODEL);
    const int cepsIdx = (fmDesc != nullptr && fmDesc->nChoices > 1)
                            ? (fmDesc->nChoices - 1) : -1;
    const bool isNn = (fmtModel > 0 && fmtModel != cepsIdx);
    const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
    const bool lpcLocked = (index == PL_PARAM_LPC_ORDER) && fmtMode == 1
                           && isNn && motor != 0;
    if (!en) ImGui::BeginDisabled();

    ImGui::PushID(index);
    const ImVec2 rowPos = ImGui::GetCursorScreenPos();
    const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
    const float gap = 8.0f;
    const float boxW = 74.0f;
    const float controlX = rowPos.x + labelW + gap;
    const float controlW = std::max(50.0f, width - labelW - gap - boxW - 6.0f);
    drawParamLabel(index, rowPos, labelW);

    char shown[48] = {};
    /* Paket I.4b: after a double-click reset the slider stays suppressed
     * until the left mouse button is released, so the still-held drag cannot
     * snap the value back to the cursor. */
    const bool sliderSuppressed = (sliderResetSuppressParam_ == index);
    ImGui::SetCursorScreenPos(ImVec2(controlX, rowPos.y));
    ImGui::SetNextItemWidth(controlW);
    if (d->type == PL_PARAM_INT && index == PL_PARAM_PORTAMENTO_MODE)
    {
        /* WP-100c: stufenloser Portamento-Slider -1..501 auf quadratischer
         * Kurve. Die untere Haelfte deckt 0..125 ms fein ab, der rechte
         * Anschlag ist Always. min/max kommen aus dem Deskriptor. */
        int v = static_cast<int>(std::lround(values[index]));
        if (v < -1) v = -1;
        if (v > 501) v = 501;
        float t;
        if (v <= -1)
            t = 0.0f;
        else if (v >= 501)
            t = 1.0f;
        else
            t = 0.02f + 0.96f * std::sqrt(static_cast<float>(v) / 500.0f);
        float tEdit = t;
        if (ImGui::SliderFloat("##v", &tEdit, 0.0f, 1.0f, "",
                               ImGuiSliderFlags_NoInput)
            && !sliderSuppressed)
        {
            int nv;
            if (tEdit <= 0.015f)
                nv = -1;
            else if (tEdit >= 0.985f)
                nv = 501;
            else
            {
                const float u = clampf((tEdit - 0.02f) / 0.96f, 0.0f, 1.0f);
                const int raw = static_cast<int>(
                    std::lround(500.0f * u * u));
                nv = (raw < 0) ? 0 : (raw > 500 ? 500 : raw);
            }
            setParamValue(index, static_cast<float>(nv));
        }
        v = static_cast<int>(std::lround(values[index]));
        if (v <= -1)
            std::snprintf(shown, sizeof(shown), "Off");
        else if (v == 0)
            std::snprintf(shown, sizeof(shown), "Overlap (0 ms)");
        else if (v <= 500)
            std::snprintf(shown, sizeof(shown), "Legato %d ms", v);
        else
            std::snprintf(shown, sizeof(shown), "Always");
    }
    else if (d->type == PL_PARAM_INT)
    {
        int v = lpcLocked ? 64 : static_cast<int>(std::lround(values[index]));
        if (ImGui::SliderInt("##v", &v, static_cast<int>(d->min),
                             static_cast<int>(d->max), "",
                             ImGuiSliderFlags_NoInput)
            && !sliderSuppressed)
        {
            setParamValue(index, static_cast<float>(v));
        }
        if (lpcLocked)
            std::snprintf(shown, sizeof(shown), "64 (NN)");
        else if (index == PL_PARAM_FIXED_REFERENCE_NOTE)
        {
            char nm[8];
            noteName(v, nm, sizeof(nm));
            std::snprintf(shown, sizeof(shown), "%s (%d)", nm, v);
        }
        else if (index == PL_PARAM_FREEZE_MIDI_CC)
        {
            if (v <= 0)
                std::snprintf(shown, sizeof(shown), "Off");
            else
                std::snprintf(shown, sizeof(shown), "CC %d", v);
        }
        else
            std::snprintf(shown, sizeof(shown), "%d", v);
    }
    else
    {
        float v = values[index];
        if (index == PL_PARAM_GLIDE_MS)
        {
            /* WP-92: 0..3000 ms auf einer kubischen Kurve. 0..200 ms bleibt
             * fein dosierbar, 3000 ms ist trotzdem in wenigen Zuegen
             * erreichbar (kein Logarithmus, damit 0 ms exakt darstellbar
             * bleibt). */
            const float maxMs = static_cast<float>(d->max);
            float t = (maxMs > 0.0f)
                ? std::pow(std::max(0.0f, v) / maxMs, 1.0f / 3.0f) : 0.0f;
            float tEdit = t;
            if (ImGui::SliderFloat("##v", &tEdit, 0.0f, 1.0f, "",
                                   ImGuiSliderFlags_NoInput)
                && !sliderSuppressed)
            {
                setParamValue(index, maxMs * tEdit * tEdit * tEdit);
            }
            v = values[index];
        }
        else if (index == PL_PARAM_HUMANIZE_FORMANT_SPREAD)
        {
            /* WP-99c: 0..50 % auf einer quadratischen Kurve. Die untere
             * Slider-Haelfte deckt 0..12.5 % ab (feine Stimmregie), die obere
             * Haelfte den experimentellen Bereich bis 50 %. Die gerundete
             * 0.5-%-Rasterung haelt Wertebox und Host-Wert konsistent. */
            const float maxPct = static_cast<float>(d->max);
            float t = (maxPct > 0.0f)
                ? std::sqrt(std::max(0.0f, std::min(v, maxPct)) / maxPct)
                : 0.0f;
            float tEdit = t;
            if (ImGui::SliderFloat("##v", &tEdit, 0.0f, 1.0f, "",
                                   ImGuiSliderFlags_NoInput)
                && !sliderSuppressed)
            {
                const float pct = maxPct * tEdit * tEdit;
                setParamValue(index, std::round(pct / 0.5f) * 0.5f);
            }
            v = values[index];
        }
        else if (index == PL_PARAM_PITCH_SEMITONES)
        {
            /* WP-116: ganze Halbtoene per Drag; Shift/Ctrl schaltet
             * stufenlos auf Cent-Feintuning (1 ct/px mit Ctrl, 5 ct/px mit
             * Shift). Textfeld, Pfeiltasten und Doppelklick-Reset bleiben
             * unveraendert erhalten. */
            const float minV = static_cast<float>(d->min);
            const float maxV = static_cast<float>(d->max);
            float vEdit = values[index];
            const bool sliderChanged = ImGui::SliderFloat(
                "##v", &vEdit, minV, maxV, "", ImGuiSliderFlags_NoInput);
            const ImGuiIO& io = ImGui::GetIO();
            const bool fineMod = io.KeyShift || io.KeyCtrl;
            if (ImGui::IsItemActivated())
            {
                pitchSliderDragRaw_ = values[index];
                pitchSliderWasFine_ = fineMod;
            }
            if (ImGui::IsItemActive() && !sliderSuppressed)
            {
                if (fineMod)
                {
                    if (!pitchSliderWasFine_)
                    {
                        pitchSliderDragRaw_ = values[index];
                        pitchSliderWasFine_ = true;
                    }
                    const float sens = io.KeyCtrl ? 0.01f : 0.05f;
                    if (io.MouseDelta.x != 0.0f)
                    {
                        pitchSliderDragRaw_ = clampf(
                            pitchSliderDragRaw_ + io.MouseDelta.x * sens,
                            minV, maxV);
                        float nv = clampf(
                            std::round(pitchSliderDragRaw_ * 100.0f) * 0.01f,
                            minV, maxV);
                        if (std::fabs(nv) < 1.0e-6f)
                            nv = 0.0f;
                        if (nv != values[index])
                        {
                            setParamValue(index, nv);
                            ImGui::MarkItemEdited(ImGui::GetItemID());
                        }
                    }
                }
                else
                {
                    pitchSliderWasFine_ = false;
                    if (sliderChanged)
                    {
                        float nv = clampf(std::round(vEdit), minV, maxV);
                        if (std::fabs(nv) < 1.0e-6f)
                            nv = 0.0f;
                        if (nv != values[index])
                            setParamValue(index, nv);
                    }
                }
            }
            v = values[index];
        }
        else if (ImGui::SliderFloat("##v", &v, static_cast<float>(d->min),
                                    static_cast<float>(d->max), "",
                                    ImGuiSliderFlags_NoInput)
                 && !sliderSuppressed)
        {
            setParamValue(index, v);
        }
        if (index == PL_PARAM_HARMONY_PULL_SEC && v < 0.02f)
            std::snprintf(shown, sizeof(shown), "Off");
        else if (index == PL_PARAM_HUMANIZE_RETRIGGER_MS && v < 0.5f)
            std::snprintf(shown, sizeof(shown), "Off");
        else if (index == PL_PARAM_HUMANIZE_RETRIGGER_MS)
            std::snprintf(shown, sizeof(shown), "%.0f ms", v);
        else if (index == PL_PARAM_VOICE_CHARACTER)
        {
            if (v < 0.5f)
                std::snprintf(shown, sizeof(shown), "Off");
            else
                std::snprintf(shown, sizeof(shown), "%.0f %%", v);
        }
        else if (fmt != nullptr)
            std::snprintf(shown, sizeof(shown), fmt, v);
        else if (d->unit != nullptr && d->unit[0] != '\0')
            std::snprintf(shown, sizeof(shown), "%.2f %s", v, d->unit);
        else
            std::snprintf(shown, sizeof(shown), "%.2f", v);
    }

    /* Focus tracking, double-click reset and the visible focus border. */
    const bool activated = ImGui::IsItemActivated();
    const bool focused = ImGui::IsItemFocused();
    const bool deactivated = ImGui::IsItemDeactivatedAfterEdit();
    const bool doubleClicked =
        en
        && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)
        && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    if (activated || focused)
        focusedSliderParam_ = index;
    /* The double-click path opens and closes its own host edit bracket, so the
     * activation of the second click must not open a second one. */
    if (activated && !doubleClicked)
        beginParamEdit(index);
    if (deactivated && !doubleClicked)
        endParamEdit(index);
    if (doubleClicked)
    {
        commitParamValue(index, static_cast<float>(d->def));
        focusedSliderParam_ = index;
        sliderResetSuppressParam_ = index;
        ImGui::ClearActiveID();
    }
    if (focusedSliderParam_ == index)
        dl->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                    ac(color, 0.9f), 3.0f, 0, 1.5f);

    /* Arrow-key stepping on the focused slider. */
    if (focusedSliderParam_ == index && editBoxParam_ < 0 && en)
    {
        const ImGuiIO& io = ImGui::GetIO();
        int dir = 0;
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true)
            || ImGui::IsKeyPressed(ImGuiKey_DownArrow, true))
            dir = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, true)
            || ImGui::IsKeyPressed(ImGuiKey_UpArrow, true))
            dir = +1;
        if (dir != 0)
        {
            float nv = values[index];
            const bool fine = io.KeyCtrl;
            const bool coarse = io.KeyShift;
            if (d->type == PL_PARAM_INT)
            {
                int step = 1;
                if (coarse)
                    step = (index == PL_PARAM_FIXED_REFERENCE_NOTE) ? 12 : 4;
                nv = static_cast<float>(std::lround(values[index]) + dir * step);
            }
            else
            {
                float step;
                if (fine)
                    step = (d->step > 0.0) ? static_cast<float>(d->step)
                                           : static_cast<float>(
                                                 (d->max - d->min) * 0.001);
                else if (index == PL_PARAM_PITCH_SEMITONES)
                    step = coarse ? 12.0f : 1.0f;
                else
                {
                    step = std::max(static_cast<float>(d->step),
                                    static_cast<float>((d->max - d->min)
                                                       / 100.0));
                    if (coarse)
                        step *= 5.0f;
                }
                nv = values[index] + dir * step;
            }
            nv = clampf(nv, static_cast<float>(d->min),
                        static_cast<float>(d->max));
            commitParamValue(index, nv);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape))
            focusedSliderParam_ = -1;
    }

    /* Value box: either an active text field or the crisp read-only box. */
    const ImVec2 bmin(controlX + controlW + 6.0f, rowPos.y);
    const ImVec2 bmax(bmin.x + boxW, bmin.y + kControlH);
    if (editBoxParam_ == index && en)
    {
        ImGui::SetCursorScreenPos(bmin);
        ImGui::SetNextItemWidth(boxW);
        const bool openedThisFrame = editBoxJustOpened_;
        if (editBoxJustOpened_)
        {
            ImGui::SetKeyboardFocusHere();
            editBoxJustOpened_ = false;
        }
        const bool submitted = ImGui::InputText(
            "##valedit", editBoxBuf_, sizeof(editBoxBuf_),
            ImGuiInputTextFlags_EnterReturnsTrue
                | ImGuiInputTextFlags_AutoSelectAll);
        const bool deactivatedEdit = ImGui::IsItemDeactivated();
        /* Paket I.4b: clicking the dark ImDrawList background outside the
         * text field must commit the typed value and close the box. */
        const bool clickedOutside =
            !openedThisFrame
            && !ImGui::IsItemHovered()
            && (ImGui::IsMouseClicked(ImGuiMouseButton_Left)
                || ImGui::IsMouseClicked(ImGuiMouseButton_Right));
        const bool escaped = ImGui::IsKeyPressed(ImGuiKey_Escape);
        if (escaped)
        {
            editBoxParam_ = -1;
            editBoxJustOpened_ = false;
        }
        else if (submitted || deactivatedEdit || clickedOutside)
        {
            float parsed = 0.0f;
            bool ok = false;
            if (index == PL_PARAM_FIXED_REFERENCE_NOTE)
            {
                int midi = 0;
                if (parseNoteNameToMidi(editBoxBuf_, &midi))
                {
                    parsed = static_cast<float>(midi);
                    ok = true;
                }
            }
            if (!ok)
            {
                char tmp[48];
                std::snprintf(tmp, sizeof(tmp), "%s", editBoxBuf_);
                for (char* p = tmp; *p != '\0'; ++p)
                    if (*p == ',')
                        *p = '.';
                char* end = nullptr;
                const double dv = std::strtod(tmp, &end);
                if (end != tmp && std::isfinite(dv))
                {
                    parsed = static_cast<float>(dv);
                    ok = true;
                }
            }
            if (ok)
            {
                if (d->type == PL_PARAM_INT)
                    parsed = static_cast<float>(std::lround(parsed));
                parsed = clampf(parsed, static_cast<float>(d->min),
                                static_cast<float>(d->max));
                commitParamValue(index, parsed);
            }
            editBoxParam_ = -1;
            if (clickedOutside)
                ImGui::ClearActiveID();
        }
    }
    else
    {
        panel(dl, bmin, bmax, t.bgInput,
              en ? t.border : ac(t.border, 0.5f), 3.0f, 1.0f);
        /* WP-100c: shrink the value text if it would clip ("Overlap (0 ms)"),
         * so the Portamento labels never overlap the box edge. */
        float fs = 9.5f;
        float tw = textWidth(shown, fs, monoFont());
        while (tw > boxW - 6.0f && fs > 7.0f)
        {
            fs -= 0.5f;
            tw = textWidth(shown, fs, monoFont());
        }
        text(dl, ImVec2(bmin.x + (boxW - tw) * 0.5f, bmin.y + 6.0f),
             en ? t.text : ac(t.text, 0.36f), shown, fs, monoFont());

        ImGui::SetCursorScreenPos(bmin);
        ImGui::InvisibleButton("##valbtn", ImVec2(boxW, kControlH));
        const bool boxHovered = ImGui::IsItemHovered();
        if (boxHovered && en)
        {
            dl->AddRect(bmin, bmax, t.borderStrong, 3.0f, 0, 1.0f);
            ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
        }
        if (en && ImGui::IsItemClicked())
        {
            editBoxParam_ = index;
            focusedSliderParam_ = index;
            if (d->type == PL_PARAM_INT)
                std::snprintf(editBoxBuf_, sizeof(editBoxBuf_), "%d",
                              static_cast<int>(std::lround(values[index])));
            else
                std::snprintf(editBoxBuf_, sizeof(editBoxBuf_), "%.2f",
                              values[index]);
            editBoxJustOpened_ = true;
        }
    }

    {
        const float rowPitch = (rowPitchOverride_ > 0.0f)
            ? rowPitchOverride_ : kRowPitch;
        ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + rowPitch));
    }
    (void)label;
    ImGui::PopID();
    if (!en) ImGui::EndDisabled();
}

void PitchLabDpfUI::drawLabeledSegmented(const char* label, int index,
                                         ImU32 color, float width,
                                         const char* const* items,
                                         int itemCount)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr || d->choices == nullptr || d->nChoices <= 0)
        return;
    /* Optional short label set (e.g. narrow windows) with the same indices. */
    const char* const* const texts = (items != nullptr) ? items : d->choices;
    const int count = (itemCount > 0) ? itemCount : d->nChoices;
    const bool en = paramEnabled(index);
    if (!en) ImGui::BeginDisabled();

    ImGui::PushID(index);
    const ImVec2 rowPos = ImGui::GetCursorScreenPos();
    const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
    const float gap = 8.0f;
    const float controlX = rowPos.x + labelW + gap;
    const float controlW = std::max(60.0f, width - labelW - gap);
    drawParamLabel(index, rowPos, labelW);

    int cur = static_cast<int>(values[index] + 0.5f);
    if (cur < 0) cur = 0;
    if (cur >= count) cur = count - 1;
    if (segmented("##seg", ImVec2(controlX, rowPos.y),
                  ImVec2(controlW, kControlH), texts, count,
                  &cur, color, en))
    {
        commitParamValue(index, static_cast<float>(cur));
    }
    {
        const float rowPitch = (rowPitchOverride_ > 0.0f)
            ? rowPitchOverride_ : kRowPitch;
        ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + rowPitch));
    }
    (void)label;
    ImGui::PopID();
    if (!en) ImGui::EndDisabled();
}

void PitchLabDpfUI::drawLabeledCombo(const char* label, int index, ImU32 color,
                                     float width)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr || d->choices == nullptr || d->nChoices <= 0)
        return;
    const bool en = paramEnabled(index);
    if (!en) ImGui::BeginDisabled();

    ImGui::PushID(index);
    const ImVec2 rowPos = ImGui::GetCursorScreenPos();
    const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
    const float gap = 8.0f;
    const float controlX = rowPos.x + labelW + gap;
    const float controlW = std::max(80.0f, width - labelW - gap);
    drawParamLabel(index, rowPos, labelW);

    ImGui::SetCursorScreenPos(ImVec2(controlX, rowPos.y));
    ImGui::SetNextItemWidth(controlW);
    int cur = static_cast<int>(values[index] + 0.5f);
    if (cur < 0) cur = 0;
    if (cur >= d->nChoices) cur = d->nChoices - 1;
    if (index == PL_PARAM_FORMANT_MODEL) {
        /* C3: NN-Modelle > 54 kHz deaktivieren und mit Hinweis markieren. */
        const bool nnBlocked = vizSampleRate() > 54000.0;
        const int cepsIdx = d->nChoices - 1;
        bool changed = false;
        if (ImGui::BeginCombo("##c", d->choices[cur])) {
            for (int i = 0; i < d->nChoices; ++i) {
                const bool isNn = (i > 0 && i != cepsIdx);
                const bool dis = nnBlocked && isNn;
                char buf[160];
                const char* label = d->choices[i];
                if (dis) {
                    std::snprintf(buf, sizeof(buf), "%s (<= 48 kHz)", label);
                    label = buf;
                }
                ImGui::PushID(i);
                if (dis) ImGui::BeginDisabled(true);
                if (ImGui::Selectable(label, i == cur) && !dis) {
                    cur = i;
                    changed = true;
                }
                if (dis) ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        if (changed)
            commitParamValue(index, static_cast<float>(cur));
    } else if (ImGui::Combo("##c", &cur, d->choices, d->nChoices)) {
        commitParamValue(index, static_cast<float>(cur));
    }
    {
        const float rowPitch = (rowPitchOverride_ > 0.0f)
            ? rowPitchOverride_ : kRowPitch;
        ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + rowPitch));
    }
    (void)color;
    (void)label;
    ImGui::PopID();
    if (!en) ImGui::EndDisabled();
}

void PitchLabDpfUI::drawParamControl(int index, ImU32 color, float width)
{
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return;

    if (d->type == PL_PARAM_CHOICE)
    {
        bool shortLabels = true;
        float maxLabelPx = 0.0f;
        for (int i = 0; i < d->nChoices; ++i)
        {
            const char* const s = (d->choices != nullptr) ? d->choices[i] : nullptr;
            if (s == nullptr || std::strlen(s) > 10)
            {
                shortLabels = false;
                break;
            }
            maxLabelPx = std::max(maxLabelPx, textWidth(s, 8.0f));
        }
        const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
        const float cellW = (width - labelW - 8.0f)
                          / static_cast<float>(std::max(1, d->nChoices));
        const bool fits = (maxLabelPx <= cellW - 4.0f);
        if (d->nChoices <= 4 && shortLabels && fits)
            drawLabeledSegmented(d->label, index, color, width);
        else
            drawLabeledCombo(d->label, index, color, width);
        return;
    }

    if (d->type == PL_PARAM_BOOL)
    {
        const bool en = paramEnabled(index);
        if (!en) ImGui::BeginDisabled();
        ImGui::PushID(index);
        const ImVec2 rowPos = ImGui::GetCursorScreenPos();
        const float labelW = clampf(width * 0.48f, 150.0f, 230.0f);
        const float gap = 8.0f;
        const float controlX = rowPos.x + labelW + gap;
        const float controlW = std::max(60.0f, width - labelW - gap);
        drawParamLabel(index, rowPos, labelW);
        const char* items[2] = { "Off", "On" };
        int cur = values[index] > 0.5f ? 1 : 0;
        if (segmented("##b", ImVec2(controlX, rowPos.y),
                      ImVec2(controlW, kControlH), items, 2, &cur, color, en))
            commitParamValue(index, cur ? 1.0f : 0.0f);
        {
            const float rowPitch = (rowPitchOverride_ > 0.0f)
                ? rowPitchOverride_ : kRowPitch;
            ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + rowPitch));
        }
        ImGui::PopID();
        if (!en) ImGui::EndDisabled();
        return;
    }

    drawLabeledSlider(d->label, index, color, width);
}

void PitchLabDpfUI::drawMotorCombo(float width)
{
    drawLabeledCombo("Pitch Engine", PL_PARAM_ENGINE_MOTOR, theme().cyan, width);
}

// ---------------------------------------------------------------------------
// Card container
// ---------------------------------------------------------------------------
bool PitchLabDpfUI::beginCard(const char* id, ImVec2 pos, ImVec2 size,
                              const char* title, ImU32 ledColor,
                              const char* badgeText, ImU32 badgeColor)
{
    const Theme& t = theme();
    ImGui::SetCursorScreenPos(pos);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgPanel));
    ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(kCardPadX, kCardPadY));
    const bool open = ImGui::BeginChild(id, size, true, 0);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 wsz = ImGui::GetWindowSize();

    char upper[160];
    size_t u = 0;
    for (; title != nullptr && title[u] != '\0' && u + 1 < sizeof(upper); ++u)
        upper[u] = static_cast<char>(std::toupper(static_cast<unsigned char>(title[u])));
    upper[u] = '\0';

    const bool hasBadge = (badgeText != nullptr && badgeText[0] != '\0');
    const float badgeW = hasBadge
        ? textWidth(badgeText, 10.5f, monoFont()) + 10.0f : 0.0f;

    /* Fixed title row, clipped clear of the badge and the header separator. */
    dl->PushClipRect(wp, ImVec2(wp.x + wsz.x - (hasBadge ? badgeW + 22.0f : 14.0f),
                                wp.y + 34.0f), false);
    led(dl, ImVec2(wp.x + kCardPadX + 3.5f, wp.y + 18.0f), 3.4f, ledColor, true);
    text(dl, ImVec2(wp.x + 26.0f, wp.y + 10.0f), t.text, upper, 13.0f);
    dl->PopClipRect();
    if (hasBadge)
    {
        badge(dl, ImVec2(wp.x + wsz.x - badgeW - kCardPadX, wp.y + 9.0f),
              badgeText, badgeColor, ac(badgeColor, 0.14f),
              ac(badgeColor, 0.50f), 18.0f);
    }

    /* Subtle header separator inside the card. */
    dl->AddLine(ImVec2(wp.x + kCardPadX, wp.y + 34.0f),
                ImVec2(wp.x + wsz.x - kCardPadX, wp.y + 34.0f),
                ac(t.border, 0.55f), 1.0f);

    /* Scroll-aware local position: the title stays fixed, the parameter
     * rows can scroll inside short deck cards. */
    ImGui::SetCursorPos(ImVec2(kCardPadX, 42.0f));
    return open;
}

void PitchLabDpfUI::endCard()
{
    ImGui::EndChild();
}

float PitchLabDpfUI::cardContentWidth() const
{
    /* Identical 14 px inner margins on both sides of every deck card; also
     * respects a scrollbar when the window is shrunk. */
    return std::max(120.0f, ImGui::GetContentRegionAvail().x);
}

END_NAMESPACE_DISTRHO
