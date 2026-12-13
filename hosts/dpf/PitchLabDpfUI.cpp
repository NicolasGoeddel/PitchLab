/*
 * PitchLab - DPF Lab UI implementation (Package I, Step 2).
 */
#include "PitchLabDpfUI.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "DistrhoUI.hpp"
#include "OpenGL.hpp"
#include "imgui_impl_opengl3.h"
/* Paket I.4b: ClearActiveID() lives in the internal API; used to end a
 * slider drag right after a double-click reset. */
#include "imgui_internal.h"

#include "DpfUiStyle.hpp"
#include "pl_beatbox_sep.h"
#include "pl_buildinfo.h"
#include "pl_chord_detect.h"
#include "pl_factor_resolver.h"
#include "pl_harmony.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"

START_NAMESPACE_DISTRHO

using namespace pldpf;

namespace {

/* Unified spacing scale (window -> band -> card). */
constexpr float kOuterPad   = 10.0f;
constexpr float kSectionGap = 8.0f;
constexpr float kBandPadX   = 12.0f;
constexpr float kBandPadY   = 8.0f;
constexpr float kCardPadX   = 14.0f;
constexpr float kCardPadY   = 10.0f;
/* WP-81c: tighter deck row pitch so all five-row cards fit at 1140x800
 * without scrollbars (5 x 29 = 145 px). */
constexpr float kRowPitch   = 29.0f;
constexpr float kControlH   = 24.0f;

bool isOneOf(int v, int a, int b) { return v == a || v == b; }

float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

int clampi(int v, int lo, int hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

/* WP-99: einheitliche Beschriftung eines Fixed-Stack-Slots. */
void stackSlotLabel(int v, char* out, std::size_t n)
{
    if (out == nullptr || n == 0)
        return;
    if (v <= PL_STACK_SLOT_OFF)
        std::snprintf(out, n, "Off");
    else if (v == 0)
        std::snprintf(out, n, "0 st");
    else
        std::snprintf(out, n, "%+d st", v);
}

const char* tabName(int tab)
{
    switch (tab)
    {
    case 0: return "Engine";
    case 1: return "Formant & Beatbox";
    case 2: return "Harmony";
    case 3: return "Humanize";
    case 4: return "Voices & Mix";
    case 5: return "MIDI & Expr";
    case 6: return "Detection";
    default: return "Engine";
    }
}

const char* tabHelpSummary(int tab)
{
    switch (tab)
    {
    case 0: return "Pitch engine, FFT window, Multi-Res and phase-lock.";
    case 1: return "Formant stage, LPC depth and beatbox pre-processing.";
    case 2: return "Diatonic key, scale, voicing and voice tracking.";
    case 3: return "Micro-timing, organic drift, onset scoop and voice dynamics.";
    case 4: return "Pitch mode, voice pool, glide and stereo mix.";
    case 5: return "MIDI expression, aftertouch and audio-to-MIDI.";
    default: return "Pitch detection, gating and tracking.";
    }
}

/* Paket I.4: rich quick-help text for every host parameter. The summary is a
 * crisp one-liner; the detail explains in plain studio English what the
 * control actually does to the sound. */
struct RichHelpText
{
    const char* summary;
    const char* detail;
};

RichHelpText paramHelpText(int index)
{
    switch (index)
    {
    case PL_PARAM_PITCH_SEMITONES:
        return { "Shifts the whole voice by a fixed number of semitones.",
                 "Turn it up to transpose higher or down to transpose lower in "
                 "musical half-steps. Twelve semitones are one octave; small "
                 "values create tight harmonies or deliberate detune." };
    case PL_PARAM_FFT_SIZE:
        return { "Sets how much detail the Phase Vocoder analyses at once.",
                 "A larger FFT resolves low notes and dense chords better but "
                 "reacts more slowly; a smaller one is snappier for speech and "
                 "fast lines. It is structural and crossfades over 15 ms." };
    case PL_PARAM_OVERSAMPLING:
        return { "Controls the internal interpolation quality of the vocoder.",
                 "8x smooths extreme shifts at a higher CPU cost; 4x is the "
                 "everyday balance. Changing it re-initialises the engine "
                 "through a short crossfade." };
    case PL_PARAM_A4:
        return { "Sets the concert pitch used as the reference for note names.",
                 "Leave it at 440 Hz unless your ensemble tunes differently. It "
                 "only changes the mapping between Hertz and note numbers, not "
                 "the sound itself." };
    case PL_PARAM_FIXED_REFERENCE_NOTE:
        return { "Chooses the root note used in Fixed Root MIDI tracking.",
                 "Every played note is tuned relative to this root, so it sets "
                 "the key centre of the harmony. You can type a MIDI number or "
                 "a name such as C4." };
    case PL_PARAM_CONFIDENCE_GATE:
        return { "Defines how sure the detector must be before it reports a pitch.",
                 "Raise it to ignore noisy or ambiguous material, lower it to "
                 "track breathy or quiet voices. Too high and short notes may "
                 "be missed." };
    case PL_PARAM_PITCH_THRESHOLD:
        return { "Sets the detector's tolerance for imperfect periodicity.",
                 "Lower values are stricter and reject noisy input; higher "
                 "values follow rougher sounds. It is the classic YIN "
                 "threshold." };
    case PL_PARAM_MIDI_OUT_ENABLED:
        return { "Turns the audio-to-MIDI output on or off.",
                 "When on, PitchLab sends notes and pitch bend to the host from "
                 "the analysed audio. Disable it if you only want audio "
                 "processing." };
    case PL_PARAM_BEND_RANGE:
        return { "Sets how far the outgoing MIDI pitch bend can move.",
                 "Choose the range your receiving instrument expects, usually "
                 "2 semitones. It affects only the generated MIDI, not the "
                 "audio." };
    case PL_PARAM_PITCH_SOURCE:
        return { "Chooses how PitchLab decides the pitch of each voice.",
                 "Free uses the offset only, Sidechain follows input 2, MIDI "
                 "Mono/Poly follow played notes, Scale follows a key, MIDI "
                 "Chord follows the chord you play, and Fixed Stack plays "
                 "fixed semitone offsets with no pitch detection at all." };
    case PL_PARAM_PITCH_REFERENCE:
        return { "Chooses how played MIDI notes are mapped to pitch.",
                 "Target tunes exactly to the note, Relative keeps the input "
                 "intonation and Fixed Root compares against the root note. It "
                 "shapes how natural or robotic the harmony feels." };
    case PL_PARAM_GLIDE_MS:
        return { "Sets how smoothly the voice slides, 0..3000 ms.",
                 "0 ms snaps instantaneously in every mode, including Scale "
                 "and MIDI Chord. Values above 0 only glide when Portamento "
                 "is Legato or Always; it shapes note slides, Harmony moves "
                 "and Free-mode pitch moves." };
    case PL_PARAM_MAX_VOICES:
        return { "Limits how many notes can sound at the same time.",
                 "More voices allow richer chords but cost more CPU. Older "
                 "notes are stolen gracefully when the limit is reached." };
    case PL_PARAM_VOICE_MIX:
        return { "Chooses how the voices are summed in level.",
                 "1/N stays level-neutral for chords, 1/sqrt(N) is louder, and "
                 "Auto AGC follows the input loudness. It changes gain, not "
                 "tuning." };
    case PL_PARAM_DRY_WET:
        return { "Blends the untouched input with the pitch-shifted signal.",
                 "At 100 % you hear only the shifted voices, at 0 % only the "
                 "dry input. Use intermediate values for parallel harmony or "
                 "subtle doubling." };
    case PL_PARAM_SPREAD:
        return { "Spreads the voices across the stereo field by pitch.",
                 "In MIDI Poly, low notes pan left and high notes right. In "
                 "Scale / MIDI Chord modes, bass stays centered while upper "
                 "choir voices spread symmetrically left and right. It has no "
                 "effect on a mono output." };
    case PL_PARAM_VELOCITY_FLOOR:
        return { "Sets the quiet end of the MIDI-out velocity curve.",
                 "Notes below this level map to the softest velocity. Adjust it "
                 "to match the dynamic range of your source." };
    case PL_PARAM_VELOCITY_CEILING:
        return { "Sets the loud end of the MIDI-out velocity curve.",
                 "Notes above this level map to full velocity. Together with "
                 "the floor it defines the outgoing dynamics." };
    case PL_PARAM_ENGINE_MOTOR:
        return { "Selects the pitch-shifting algorithm behind the voices.",
                 "Phase Vocoder is clean but slower, PSOLA is natural for "
                 "vocals, Pitch-Sync FFT follows the fundamental, WSOLA is "
                 "robust, and Multi-Res FFT combines bands. Switching "
                 "crossfades over 15 ms." };
    case PL_PARAM_FORMANT_SHIFT:
        return { "Decides whether the vocal formants stay put or follow the pitch.",
                 "At 100 % the timbre keeps its size while the pitch moves, "
                 "avoiding chipmunk artefacts. Lower values let the formants "
                 "travel with the pitch." };
    case PL_PARAM_FORMANT_MIX:
        return { "Sets how strongly the formant stage is applied.",
                 "100 % gives full formant preservation, 0 % is neutral. "
                 "Reduce it if the correction sounds too coloured." };
    case PL_PARAM_PITCH_MIN_HZ:
        return { "Sets the lowest pitch the detector will look for.",
                 "Lower it for bass or kick-heavy material, raise it to avoid "
                 "triggering on rumble. It pairs with the maximum." };
    case PL_PARAM_PITCH_MAX_HZ:
        return { "Sets the highest pitch the detector will look for.",
                 "Raise it for whistling or high vocals, lower it to ignore "
                 "harmonics. It pairs with the minimum." };
    case PL_PARAM_LPC_ORDER:
        return { "Sets the resolution of the LPC formant analysis.",
                 "Higher orders model more formant detail but need more "
                 "computation. With an NN formant model it is locked to 64." };
    case PL_PARAM_TRACKING_RESPONSIVENESS:
        return { "Changes how quickly pitch tracking follows the input.",
                 "Above 1 is slower and smoother, below 1 is faster and more "
                 "reactive. Use it to tame jitter or to catch fast lines." };
    case PL_PARAM_FORMANT_MODE:
        return { "Chooses how the formant stage treats the spectral envelope.",
                 "Off bypasses it, Preserve keeps the envelope in place and "
                 "Flatten removes it. Preserve is the natural vocal setting." };
    case PL_PARAM_PSYNC_WINDOW_MS:
        return { "Sets the maximum analysis window of the Pitch-Sync FFT.",
                 "Longer windows catch lower notes but add fixed latency. The "
                 "window length directly defines the reported delay." };
    case PL_PARAM_PITCH_WHEEL_RANGE:
        return { "Sets how far an incoming pitch wheel bends the voices.",
                 "Match it to your controller's bend range, usually 2 "
                 "semitones. Zero disables incoming bending." };
    case PL_PARAM_VELOCITY_DEPTH:
        return { "Sets how much note velocity changes loudness.",
                 "At 0 % every note is equally loud; at 100 % soft and hard "
                 "playing translate fully. It applies per voice in MIDI "
                 "modes." };
    case PL_PARAM_MOD_DEPTH_CENTS:
        return { "Sets the maximum vibrato depth from mod wheel and aftertouch.",
                 "Higher values give a wider, more expressive vibrato. It is "
                 "scaled by CC1 or pressure, so the wheel still controls the "
                 "amount." };
    case PL_PARAM_AFTERTOUCH_MODE:
        return { "Chooses what aftertouch controls.",
                 "Off ignores it, Gain turns pressure into loudness and Vibrato "
                 "turns it into pitch movement. It makes held notes respond to "
                 "your touch." };
    case PL_PARAM_MULTIRES_SHORT_FFT:
        return { "Sets the high-band FFT size of the Multi-Res engine.",
                 "Auto adapts to the sample rate; fixed sizes trade transient "
                 "sharpness against smearing. Keep it smaller than the main "
                 "FFT." };
    case PL_PARAM_MULTIRES_SPLIT_HZ:
        return { "Sets the crossover between the low and high band.",
                 "Below the split the long FFT keeps pitch detail, above it the "
                 "short FFT keeps transients crisp. Move it until sibilance and "
                 "attacks sound clean." };
    case PL_PARAM_BEATBOX_BYPASS:
        return { "Separates drums from vocals before pitch shifting.",
                 "When on, kicks and snares pass through unpitched at unity "
                 "gain. It adds about 21 ms latency while active." };
    case PL_PARAM_FORMANT_MODEL:
        return { "Chooses the formant model used in Preserve mode.",
                 "Classic LPC is the built-in analysis; Cepstrum LPC uses the "
                 "smooth Phase-Vocoder log envelope for softer highs with full "
                 "bass; NN models add learned detail (locking LPC order to 64)." };
    case PL_PARAM_HARMONY_KEY:
        return { "Sets the root key of the diatonic Scale pitch mode.",
                 "All harmony voices snap to this key and scale. Choose the "
                 "key your song is in; the twelve-note strip shows the active "
                 "scale tones instantly." };
    case PL_PARAM_HARMONY_SCALE:
        return { "Chooses the scale used for snapping and stacking voices.",
                 "Major, minor modes, modal colours, pentatonics and blues. "
                 "Every generated voice stays inside this scale, so chords "
                 "sound intentional rather than random." };
    case PL_PARAM_HARMONY_VOICING:
        return { "Chooses the fixed roles added around the sung note.",
                 "From a single third or fifth up to a four-part seventh chord "
                 "or a tight cluster. Each role owns a fixed voice slot, so "
                 "the harmony never reshuffles between notes." };
    case PL_PARAM_HARMONY_TRACK:
        return { "Blends between the singer's expression and exact tuning.",
                 "0 % follows vibrato and scoops for a natural choir; 100 % "
                 "locks every voice to equal temperament for a tight, produced "
                 "sound. 100 % is the old Snap to Note default." };
    case PL_PARAM_HARMONY_CHORD_HOLD:
        return { "Keeps the recognised MIDI chord after you release the keys.",
                 "On holds the last chord until the next one is played, so the "
                 "choir keeps singing through short gaps. Off releases the "
                 "harmony voices smoothly as soon as the chord ends." };
    case PL_PARAM_HARMONY_PULL_SEC:
        return { "Adds a slow intonation gravity toward the sung note.",
                 "Off leaves every voice where it is. 0.2..4 s is the time "
                 "constant: fast vibrato passes through almost untouched, while "
                 "a steady sharp or flat drift is gently pulled back to pitch." };
    case PL_PARAM_HARMONY_AVOID_LEAD:
        return { "Keeps harmony voices off the sung lead note.",
                 "On moves any choir voice that would land on the lead up or "
                 "down to the next scale or chord tone, so the melody stays "
                 "clearly separate from the choir." };
    case PL_PARAM_HARMONY_MOTION:
        return { "Blends between a calm pad and a choir that follows you.",
                 "0 % holds the upper voices as a steady pad; 100 % lets "
                 "baritone, tenor, alto and soprano move with the melody "
                 "inside their vocal ranges. The bass always stays anchored "
                 "deep in G1-D3." };
    case PL_PARAM_HARMONY_SLOT_1:
    case PL_PARAM_HARMONY_SLOT_2:
    case PL_PARAM_HARMONY_SLOT_3:
    case PL_PARAM_HARMONY_SLOT_4:
    case PL_PARAM_HARMONY_SLOT_5:
    case PL_PARAM_HARMONY_SLOT_6:
    case PL_PARAM_HARMONY_SLOT_7:
    case PL_PARAM_HARMONY_SLOT_8:
        return { "Assigns a vocal register to this Custom Choir slot.",
                 "Bass G1-D3, Baritone E2-A3, Tenor A2-F4, Alto F3-D5 and "
                 "Soprano C4-F6 stay in their fixed ranges. Follow slots move "
                 "a third or fifth around the melody. Off leaves the slot "
                 "silent." };
    case PL_PARAM_HUMANIZE_AMOUNT:
        return { "Sets how strongly the voices are humanized.",
                 "0 % is a bit-identical bypass with zero extra main latency. "
                 "Raising it adds micro-timing, slow pitch drift, an onset "
                 "scoop and subtle level variation per voice, so chords sound "
                 "like an ensemble instead of one frozen source." };
    case PL_PARAM_HUMANIZE_TIMING_MS:
        return { "Spreads the voices in time by up to 30 ms.",
                 "Each voice gets a deterministic staggered lag with a little "
                 "onset jitter. Voice 0 stays tighter so the bass anchors the "
                 "chord, while upper voices bloom naturally. Changes crossfade "
                 "over 25 ms, so re-triggering never clicks." };
    case PL_PARAM_HUMANIZE_DETUNE_CENTS:
        return { "Scales static intonation offset and slow vocal drift.",
                 "Small values sound like a tight studio singer; larger values "
                 "add the 4..14 cent wander measured on real voices. The drift "
                 "is smooth and one-over-f-like, never a cheap LFO." };
    case PL_PARAM_HUMANIZE_SCOOP:
        return { "Sets how far voices scoop into the note from below.",
                 "At each onset the pitch starts slightly flat and settles "
                 "within 45..95 ms, with a tiny overshoot before locking. 0 % "
                 "removes the scoop; 100 % gives a very expressive entry." };
    case PL_PARAM_HUMANIZE_DYNAMICS:
        return { "Adds a subtle level difference between voices.",
                 "Up to +/-1.5 dB per voice, smoothed over 30 ms. It keeps "
                 "the choir from sounding like a single static waveform and "
                 "gives the chord a natural breathing quality." };
    case PL_PARAM_HUMANIZE_FORMANT_SPREAD:
        return { "Spreads formant frequencies per voice for distinct timbres.",
                 "Spreads formant frequencies per voice (+/-%) for distinct "
                 "choir timbres. Requires Formant Mode: Preserve." };
    /* WP-99: Fixed Stack slots and Fill. */
    case PL_PARAM_STACK_SLOT_1:
    case PL_PARAM_STACK_SLOT_2:
    case PL_PARAM_STACK_SLOT_3:
    case PL_PARAM_STACK_SLOT_4:
    case PL_PARAM_STACK_SLOT_5:
    case PL_PARAM_STACK_SLOT_6:
    case PL_PARAM_STACK_SLOT_7:
    case PL_PARAM_STACK_SLOT_8:
        return { "Sets one fixed semitone offset of the Fixed Stack.",
                 "Off leaves the slot silent. -24..+24 transpose that voice "
                 "relative to the input; repeated offsets are allowed, so "
                 "several 0 st slots create a unison chorus. Master Pitch and "
                 "Pitch Bend move all active slots together." };
    case PL_PARAM_STACK_FILL:
        return { "Repeats the active stack slots up to Max Voices.",
                 "On cycles the active offsets round-robin until Max Voices "
                 "sound, turning a single 0 st slot into an 8- or 16-voice "
                 "unison chorus. Off plays exactly the active slots." };
    /* WP-100: Voice Unison / adaptives Voice-Fill. */
    case PL_PARAM_VOICE_UNISON:
        return { "Doubles notes or harmony voices up to Max Voices.",
                 "Off (1x) is the bit-identical single-voice sound. 2x/3x/4x "
                 "give every MIDI note or harmony part that many voices; Fill "
                 "spreads the free slots evenly and tops up after a short "
                 "debounce. A new key steals a copy first, never a held chord "
                 "note. Works in MIDI Poly, MIDI Mono, Scale and MIDI Chord, "
                 "adds 0 ms latency. Pair it with Humanize, Formant Spread, "
                 "Stereo Spread and the 1/N voice mix." };
    case PL_PARAM_CHOIR_BASS_DB:
        return { "Shapes the low end of the wet choir bus only.",
                 "A 150 Hz low-shelf on the harmony signal; the dry lead "
                 "stays untouched, 0 dB is an exact bypass and it adds zero "
                 "latency. Boost for fuller low Phase-Vocoder voices, cut to "
                 "remove mud from dense chords." };
    case PL_PARAM_CHOIR_AIR_DB:
        return { "Shapes the top end of the wet choir bus only.",
                 "A 3.5 kHz high-shelf on the harmony signal; the dry lead "
                 "stays untouched, 0 dB is an exact bypass and it adds zero "
                 "latency. A gentle cut tucks WSOLA/PSOLA harmonies softly "
                 "behind the dry lead, a boost adds shimmer." };
    case PL_PARAM_PORTAMENTO_MODE:
        return { "How far a note gap may be and still slide, from Off to Always.",
                 "One slider covers MIDI Mono, MIDI Poly, Scale and MIDI "
                 "Chord. Off: every new note or harmony target starts on "
                 "pitch. Overlap (0 ms): slides only when the previous key is "
                 "still held. Legato 1..500 ms: also slides from a key you "
                 "just released within that gap, so common tones stay put "
                 "(C-E-G to C-F-A: C stays, E to F, G to A). Always: slides "
                 "even after a long pause. In Scale and MIDI Chord a vocal or "
                 "chord pause longer than the window resets the slide; Glide "
                 "0 ms still snaps in every mode." };
    case PL_PARAM_DETECTION_PROFILE:
        return { "Selects source-specific pitch detection rules.",
                 "Vocal protects against vocal fry and fast melisma. Bass "
                 "disables vocal-fry rescue for lower latency and guards "
                 "against pluck-thump and string-damping octave jumps." };
    case PL_PARAM_LEVEL_GATE_DB:
        return { "Sets the minimum input loudness for pitch detection.",
                 "At -66 dBFS almost everything is tracked. Raise it "
                 "(-40 to -30 dBFS) to ignore pickup hum, fret noise and "
                 "quiet ringing strings." };
    case PL_PARAM_DETECTOR_SYNC_MODE:
        return { "Chooses how the detector lookahead is set.",
                 "Off adds no latency. Auto derives the target from Detection "
                 "Profile and Pitch Min and drops to 0 ms in Free or Fixed "
                 "Root, so modes without pitch detection never pay extra "
                 "latency. Manual uses the Sync Target slider. Only the mode "
                 "switch is structural and crossfades over 15 ms." };
    case PL_PARAM_DETECTOR_SYNC_MS:
        return { "Manual detector lookahead target in milliseconds.",
                 "Sets a target latency (0..80 ms), used only when Detector "
                 "Sync is Manual. Fast motors such as WSOLA or PSOLA are "
                 "pre-delayed so their new note starts only after the detector "
                 "has caught up, while the detector itself keeps reading the "
                 "live input. Slow motors such as the Phase Vocoder already "
                 "exceed the target and stay untouched; Dry/Wet stay "
                 "sample-aligned. Not automatable." };
    case PL_PARAM_WET_ATTACK_SWELL_MS:
        return { "Blooms the wet voices in after detector transitions.",
                 "On a pluck, a short grain flush or a brief unvoiced moment "
                 "the wet harmony bus ducks smoothly and rises back over this "
                 "time. It costs zero extra latency and never touches the dry "
                 "lead. Active in Scale, MIDI Chord and MIDI Mono/Poly without "
                 "Fixed Root; 0 ms = Off." };
    /* WP-97: switchable detectors + separate sidechain detection. */
    case PL_PARAM_PITCH_DETECTOR:
        return { "Chooses how Input 1 (Main) is pitch-tracked.",
                 "YIN is the legacy detector: bit-identical, very stable on "
                 "vocal consonant bursts and staccato chords. YIN Fast is "
                 "backward-anchored and locks low bass notes about 16 ms "
                 "earlier. MPM uses one FFT per window, is CPU-cheapest and "
                 "locks riffs and high notes fastest." };
    case PL_PARAM_REF_PITCH_DETECTOR:
        return { "Chooses how Input 2 (Sidechain) is pitch-tracked.",
                 "Same three algorithms as Input 1 but fully independent: "
                 "YIN, YIN Fast or MPM. Only active in Sidechain pitch mode, "
                 "yet editable at any time so you can pre-configure it." };
    case PL_PARAM_REF_DETECTION_PROFILE:
        return { "Selects the sidechain detection profile.",
                 "Vocal protects against vocal fry and fast melisma; Bass "
                 "disables fry rescue for lower latency and guards against "
                 "pluck-thump and string-damping octave jumps. Only active in "
                 "Sidechain pitch mode." };
    case PL_PARAM_REF_PITCH_MIN_HZ:
        return { "Sets the lowest sidechain pitch to look for.",
                 "Lower it for bass on Input 2 (25..60 Hz), raise it to ignore "
                 "rumble. Independent from Input 1's Pitch Min." };
    case PL_PARAM_REF_PITCH_MAX_HZ:
        return { "Sets the highest sidechain pitch to look for.",
                 "Raise it for whistling on Input 2, lower it to ignore "
                 "harmonics. Independent from Input 1's Pitch Max." };
    case PL_PARAM_REF_LEVEL_GATE_DB:
        return { "Sets the minimum Input 2 loudness for pitch detection.",
                 "-66 dBFS tracks almost everything; -36 dBFS is the factory "
                 "sidechain-bass setting that ignores quiet ringing strings." };
    default:
        return { "", "" };
    }
}

/* Builds the muted footer line for the quick-help popover. */
void buildParamMeta(int index, bool swap, char* out, std::size_t n)
{
    if (out == nullptr || n == 0)
        return;
    out[0] = '\0';
    const PL_ParamDesc* d = pl_params_at(index);
    if (d == nullptr)
        return;
    const char* live = d->automatable ? "Live automatable" : "Live Ctrl only";
    const char* swapPrefix = swap ? "Crossfade swap (15 ms) · " : "";

    if (d->type == PL_PARAM_CHOICE)
    {
        char choices[160] = {};
        for (int i = 0; i < d->nChoices; ++i)
        {
            if (i > 0)
                std::snprintf(choices + std::strlen(choices),
                              sizeof(choices) - std::strlen(choices), " / ");
            std::snprintf(choices + std::strlen(choices),
                          sizeof(choices) - std::strlen(choices), "%s",
                          d->choices[i]);
        }
        std::snprintf(out, n, "%sChoices: %s · %s", swapPrefix, choices, live);
        return;
    }
    if (d->type == PL_PARAM_BOOL)
    {
        std::snprintf(out, n, "%sOn/Off · %s", swapPrefix, live);
        return;
    }
    const char* unit = (d->unit != nullptr) ? d->unit : "";
    if (d->type == PL_PARAM_INT)
        std::snprintf(out, n,
                      "%sRange: %d..%d %s · Default: %d %s · %s",
                      swapPrefix, static_cast<int>(d->min),
                      static_cast<int>(d->max), unit,
                      static_cast<int>(d->def), unit, live);
    else
        std::snprintf(out, n,
                      "%sRange: %g..%g %s · Default: %g %s · %s",
                      swapPrefix, d->min, d->max, unit, d->def, unit, live);
}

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
    }
}

void PitchLabDpfUI::syncActivePresetFromPlugin()
{
    if (plugin == nullptr)
    {
        activePresetName_.clear();
        return;
    }

    activePresetName_ = plugin->uiActivePreset();
    if (!activePresetName_.empty()
        && presetMgr_.findByName(activePresetName_) == nullptr)
        activePresetName_.clear();

    presetModalSelected_ = activePresetIndex();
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

    savedW_ = plugin->uiSavedWidth();
    savedH_ = plugin->uiSavedHeight();
    savedStageTab_ = clampi(plugin->uiSavedStageTab(), 0, 3);
    savedDeckTab_ = clampi(plugin->uiSavedDeckTab(), 0, 5);
    savedDeckCollapsed_ = clampi(plugin->uiSavedDeckCollapsed(), 0, 1);

    viz_.setTab(savedStageTab_);
    deckTab_ = savedDeckTab_;
    deckCollapsed_ = (savedDeckCollapsed_ != 0);

    syncActivePresetFromPlugin();
    applySavedWindowSize();
}

void PitchLabDpfUI::persistUiState()
{
    if (plugin == nullptr || applyingHostState_)
        return;

    char buf[16];

    const int stageTab = clampi(viz_.tab(), 0, 3);
    if (stageTab != savedStageTab_)
    {
        savedStageTab_ = stageTab;
        std::snprintf(buf, sizeof(buf), "%d", stageTab);
        setState("uiStageTab", buf);
    }

    const int deckTab = clampi(deckTab_, 0, 5);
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
}

void PitchLabDpfUI::onResize(const ResizeEvent& ev)
{
    UI::onResize(ev);

    if (applyingHostState_)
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
    switch (index)
    {
    case PL_PARAM_ENGINE_MOTOR:
    case PL_PARAM_FFT_SIZE:
    case PL_PARAM_OVERSAMPLING:
    case PL_PARAM_PSYNC_WINDOW_MS:
    case PL_PARAM_MULTIRES_SHORT_FFT:
    case PL_PARAM_BEATBOX_BYPASS:
    case PL_PARAM_DETECTOR_SYNC_MODE:
        return true;
    case PL_PARAM_DETECTOR_SYNC_MS:
        /* Nur im Manual-Modus aendert der Regler die wirksame Latenz. */
        return static_cast<int>(values[PL_PARAM_DETECTOR_SYNC_MODE] + 0.5f)
               == PL_POLY_SYNC_MANUAL;
    default:
        return false;
    }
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

// ---------------------------------------------------------------------------
// WP-94: preset actions
// ---------------------------------------------------------------------------
int PitchLabDpfUI::activePresetIndex() const
{
    if (activePresetName_.empty())
        return -1;
    return presetMgr_.indexOf(activePresetName_);
}

const DpfPreset* PitchLabDpfUI::selectedPreset() const
{
    const std::vector<DpfPreset>& list = presetMgr_.presets();
    if (presetModalSelected_ >= 0
        && presetModalSelected_ < static_cast<int>(list.size()))
        return &list[static_cast<std::size_t>(presetModalSelected_)];
    return nullptr;
}

bool PitchLabDpfUI::isPresetDirty() const
{
    if (activePresetName_.empty())
        return false;

    const DpfPreset* const preset = presetMgr_.findByName(activePresetName_);
    if (preset == nullptr)
        return false;

    const int phaseLock = (plugin != nullptr) ? plugin->uiPhaseLock() : 1;
    if (phaseLock != preset->phaseLockMode)
        return true;

    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        if (d == nullptr)
            continue;
        if (d->type == PL_PARAM_INT || d->type == PL_PARAM_CHOICE
            || d->type == PL_PARAM_BOOL)
        {
            if (std::lround(values[i]) != std::lround(preset->params[i]))
                return true;
        }
        else if (std::fabs(values[i] - preset->params[i]) > 1.0e-4f)
        {
            return true;
        }
    }
    return false;
}

void PitchLabDpfUI::activatePreset(int index)
{
    const std::vector<DpfPreset>& list = presetMgr_.presets();
    if (index < 0 || index >= static_cast<int>(list.size()))
        return;

    /* Copy before applying: a host state callback may refresh/replace the
     * manager list while the parameters are being written. */
    const DpfPreset preset = list[static_cast<std::size_t>(index)];

    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        if (std::fabs(values[i] - preset.params[i]) > 1.0e-6f)
        {
            beginParamEdit(i);
            setParamValue(i, preset.params[i]);
            endParamEdit(i);
        }
    }

    if (plugin != nullptr)
        plugin->uiSetPhaseLock(preset.phaseLockMode);

    activePresetName_ = preset.name;
    presetModalSelected_ = index;
    setState("activePreset", activePresetName_.c_str());
}

void PitchLabDpfUI::saveActivePreset()
{
    if (activePresetName_.empty())
        return;
    const DpfPreset* const preset = presetMgr_.findByName(activePresetName_);
    if (preset == nullptr)
        return;

    const std::string name = preset->name;
    const int phaseLock = (plugin != nullptr) ? plugin->uiPhaseLock()
                                              : preset->phaseLockMode;
    const uint32_t latency = (plugin != nullptr) ? plugin->uiReportedLatency() : 0u;
    double sampleRate = (plugin != nullptr) ? plugin->uiSampleRate() : 48000.0;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;

    DpfPresetMeta meta;
    meta.modifiedUtc = DpfPresetManager::nowUtcIso8601();
    meta.latencySamples = latency;
    meta.latencyMs = 1000.0 * static_cast<double>(latency) / sampleRate;
    meta.sampleRate = sampleRate;

    if (presetMgr_.saveOverwrite(name, values, phaseLock, meta))
    {
        activePresetName_ = name;
        presetModalSelected_ = presetMgr_.indexOf(name);
        setState("activePreset", activePresetName_.c_str());
    }
}

void PitchLabDpfUI::stepPreset(int delta)
{
    const int count = static_cast<int>(presetMgr_.presets().size());
    if (count <= 0)
        return;

    const int current = activePresetIndex();
    int next = 0;
    if (current < 0)
        next = (delta > 0) ? 0 : count - 1;
    else
        next = ((current + delta) % count + count) % count;

    activatePreset(next);
}

void PitchLabDpfUI::openPresetsModal(bool createMode, bool fromPlus)
{
    presetsOpen_ = true;
    presetsJustOpened_ = true;
    presetModalOpenedFromPlus_ = fromPlus;

    if (createMode)
    {
        presetModalSubMode_ = ModalCreate;
        presetNameBuf_[0] = '\0';
        presetModalFocusInput_ = true;
        presetModalSelected_ = activePresetIndex();
    }
    else
    {
        presetModalSubMode_ = ModalNormal;
        presetModalFocusInput_ = false;
        presetModalSelected_ = activePresetIndex();
        if (presetModalSelected_ < 0 && !presetMgr_.presets().empty())
            presetModalSelected_ = 0;
    }
}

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
    case PL_PARAM_LPC_ORDER:
    {
        const int fModel = static_cast<int>(values[PL_PARAM_FORMANT_MODEL] + 0.5f);
        const PL_ParamDesc* fmDesc = pl_params_at(PL_PARAM_FORMANT_MODEL);
        const int cepsIdx = (fmDesc != nullptr && fmDesc->nChoices > 1)
                                ? (fmDesc->nChoices - 1) : -1;
        const bool isNn = (fModel > 0 && fModel != cepsIdx);
        if (fMode == 0 || motor == 0)
            return false;
        if (fMode == 1 && isNn)
            return false; /* Locked to 64 while an NN formant model is active. */
        return true;
    }
    case PL_PARAM_PITCH_REFERENCE:
        return isOneOf(source, 2, 3);
    case PL_PARAM_DETECTOR_SYNC_MS:
        return static_cast<int>(values[PL_PARAM_DETECTOR_SYNC_MODE] + 0.5f)
               == PL_POLY_SYNC_MANUAL;
    case PL_PARAM_FIXED_REFERENCE_NOTE:
        return isOneOf(source, 2, 3) && ref == 2;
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
        beginParamEdit(index);
        setParamValue(index, static_cast<float>(d->def));
        endParamEdit(index);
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
            beginParamEdit(index);
            setParamValue(index, nv);
            endParamEdit(index);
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
                if (end != tmp)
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
                beginParamEdit(index);
                setParamValue(index, parsed);
                endParamEdit(index);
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
        setParamValue(index, static_cast<float>(cur));
    }
    ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + kRowPitch));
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
    if (ImGui::Combo("##c", &cur, d->choices, d->nChoices))
        setParamValue(index, static_cast<float>(cur));
    ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + kRowPitch));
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
            setParamValue(index, cur ? 1.0f : 0.0f);
        ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + kRowPitch));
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

// ---------------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawHeader(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 cursorSave = ImGui::GetCursorScreenPos();
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgPanel, t.border,
          3.0f, 1.0f);

    /* Brand. */
    const ImVec2 mark(pos.x + kBandPadX, pos.y + 11.0f);
    panel(dl, mark, ImVec2(mark.x + 28.0f, mark.y + 28.0f), ac(t.cyan, 0.12f),
          t.cyan, 3.0f, 1.0f);
    text(dl, ImVec2(mark.x + 8.0f, mark.y + 7.0f), t.cyan, "PL", 12.0f, monoFont());
    text(dl, ImVec2(mark.x + 38.0f, pos.y + 8.0f), t.text, "PitchLab", 15.0f);
    const float brandRight = mark.x + 38.0f + textWidth("PitchLab", 15.0f);

    /* WP-94: free the header for the preset bar on narrow windows. */
    if (size.x >= 940.0f)
        text(dl, ImVec2(mark.x + 38.0f, pos.y + 28.0f), t.textSecond,
             "Modular Realtime Pitch & Harmonizer Lab", 10.0f);

    /* Paket I.4b: the build tag sits right next to the wordmark and is hidden
     * on narrow windows so it never crowds the telemetry tiles. */
    if (size.x >= 1060.0f)
    {
        char build[64];
        std::snprintf(build, sizeof(build), "v%s · %.8s", PL_BUILD_VERSION,
                      PL_BUILD_GIT_HASH);
        const float vx = brandRight + 10.0f;
        text(dl, ImVec2(vx, pos.y + 12.0f), t.textMuted, build, 9.5f,
             monoFont());
    }

    const double sr = (plugin != nullptr) ? plugin->uiSampleRate() : 48000.0;
    const uint32_t lat = (plugin != nullptr) ? plugin->uiReportedLatency() : 0u;
    const double totalMs = (sr > 0.0) ? (1000.0 * static_cast<double>(lat) / sr) : 0.0;
    const int bb = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
    const int bbSmp = (bb > 0) ? pl_beatbox_sep_nominal_latency(sr) : 0;
    const double bbMs = (sr > 0.0) ? (1000.0 * static_cast<double>(bbSmp) / sr) : 0.0;
    const double engMs = std::max(0.0, totalMs - bbMs);

    /* Paket I.4b: uniform 34 px telemetry tiles, right to left:
     * OUT | DSP | LATENCY | SR. */
    const float tileY   = pos.y + 8.0f;
    const float tileH   = 34.0f;
    const float tileGap = 8.0f;
    const float inner   = 10.0f;
    float tx = pos.x + size.x - kBandPadX;

    /* Tile 4 - OUT (stereo peak meter). */
    {
        const float w = 88.0f;
        const ImVec2 mn(tx - w, tileY);
        const ImVec2 mx(tx, tileY + tileH);
        panel(dl, mn, mx, t.bgInput, t.border, 3.0f, 1.0f);
        const float peak = (plugin != nullptr)
            ? clampf(plugin->telemetry().getPeakOut(), 0.0f, 1.0f) : 0.0f;
        const bool clip = peak > 0.98f;
        char peakTxt[24];
        if (peak <= 1.0e-5f)
            std::snprintf(peakTxt, sizeof(peakTxt), "-inf");
        else if (clip)
            std::snprintf(peakTxt, sizeof(peakTxt), "CLIP");
        else
            std::snprintf(peakTxt, sizeof(peakTxt), "%.0f dB", linearToDb(peak));
        text(dl, ImVec2(mn.x + inner, tileY + 4.0f), t.textMuted, "OUT",
             8.5f, monoFont());
        textRight(dl, ImVec2(mx.x - inner, tileY + 4.0f),
                  clip ? t.rose : t.textMuted, peakTxt, 8.5f, monoFont());
        const float barL = mn.x + inner;
        const float barR = mx.x - inner;
        meter(dl, ImVec2(barL, tileY + 18.0f), ImVec2(barR, tileY + 22.0f),
              peak, clip ? t.rose : t.emerald, t.bgElevated, false);
        meter(dl, ImVec2(barL, tileY + 24.0f), ImVec2(barR, tileY + 28.0f),
              peak, clip ? t.rose : t.emerald, t.bgElevated, false);
        tx -= w + tileGap;
    }

    /* Tile 3 - DSP load with colour-coded bar. */
    {
        const float w = 92.0f;
        const ImVec2 mn(tx - w, tileY);
        const ImVec2 mx(tx, tileY + tileH);
        panel(dl, mn, mx, t.bgInput, t.border, 3.0f, 1.0f);
        const float pct = (plugin != nullptr)
            ? clampf(plugin->telemetry().getDspLoad(), 0.0f, 999.0f) : 0.0f;
        const ImU32 col = (pct > 80.0f) ? t.rose
                        : ((pct >= 50.0f) ? t.amber : t.emerald);
        char pctTxt[24];
        std::snprintf(pctTxt, sizeof(pctTxt), "%.0f%%", pct);
        text(dl, ImVec2(mn.x + inner, tileY + 4.0f), t.textMuted, "DSP",
             8.5f, monoFont());
        textRight(dl, ImVec2(mx.x - inner, tileY + 4.0f), col, pctTxt,
                  9.5f, monoFont());
        const float barL = mn.x + inner;
        const float barR = mx.x - inner;
        const float barY = tileY + 20.0f;
        dl->AddRectFilled(ImVec2(barL, barY), ImVec2(barR, barY + 6.0f),
                          t.bgElevated, 2.0f);
        const float fillW = (barR - barL) * clampf(pct / 100.0f, 0.0f, 1.0f);
        if (fillW > 0.5f)
            dl->AddRectFilled(ImVec2(barL, barY),
                              ImVec2(barL + fillW, barY + 6.0f), col, 2.0f);
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(mn, mx))
            ImGui::SetTooltip("Audio-thread CPU load relative to host buffer "
                              "budget (green <50%%, amber 50-80%%, red >80%%).");
        tx -= w + tileGap;
    }

    /* Tile 2 - LATENCY (engine + beatbox breakdown). */
    {
        const float w = 128.0f;
        const ImVec2 mn(tx - w, tileY);
        const ImVec2 mx(tx, tileY + tileH);
        panel(dl, mn, mx, t.bgInput, t.border, 3.0f, 1.0f);
        char split[32];
        if (bb > 0)
            std::snprintf(split, sizeof(split), "%.0f+%.0f", engMs, bbMs);
        else
            std::snprintf(split, sizeof(split), "%u smp", lat);
        char totalTxt[32];
        std::snprintf(totalTxt, sizeof(totalTxt), "%.1f ms", totalMs);
        text(dl, ImVec2(mn.x + inner, tileY + 4.0f), t.textMuted, "LATENCY",
             8.5f, monoFont());
        textRight(dl, ImVec2(mx.x - inner, tileY + 4.0f), t.textMuted, split,
                  8.5f, monoFont());
        text(dl, ImVec2(mn.x + inner, tileY + 17.0f), t.text, totalTxt, 11.0f,
             monoFont());
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(mn, mx))
            ImGui::SetTooltip("Total: %.1f ms (%u smp) — Engine %.1f ms + "
                              "Beatbox %.1f ms", totalMs, lat, engMs, bbMs);
        tx -= w + tileGap;
    }

    /* Tile 1 - SR. */
    {
        const float w = 86.0f;
        const ImVec2 mn(tx - w, tileY);
        const ImVec2 mx(tx, tileY + tileH);
        panel(dl, mn, mx, t.bgInput, t.border, 3.0f, 1.0f);
        char srTxt[32];
        std::snprintf(srTxt, sizeof(srTxt), "%.1f kHz", sr / 1000.0);
        text(dl, ImVec2(mn.x + inner, tileY + 4.0f), t.textMuted, "SR",
             8.5f, monoFont());
        text(dl, ImVec2(mn.x + inner, tileY + 17.0f), t.text, srTxt, 11.0f,
             monoFont());
        tx -= w;
    }

    /* WP-94: preset strip immediately left of SR. A flashing SWAP badge is
     * placed between the strip and SR only when the remaining space is still
     * wide enough; otherwise it is skipped so nothing can overlap at 760 px. */
    const float swapWidth = textWidth("SWAP 15 ms", 10.5f, monoFont()) + 10.0f;
    float presetRight = tx - tileGap;
    if (nowSeconds() < swapFlashUntil_)
    {
        const float swapLeft = tx - tileGap - swapWidth;
        if (swapLeft - 10.0f - brandRight >= 150.0f)
        {
            const float a = 0.55f + 0.45f * static_cast<float>(
                0.5 + 0.5 * std::sin(nowSeconds() * 22.0));
            const ImVec2 bmin(swapLeft, tileY + (tileH - 22.0f) * 0.5f);
            badge(dl, bmin, "SWAP 15 ms", ac(t.amber, a), ac(t.amber, 0.16f),
                  ac(t.amber, 0.55f), 22.0f);
            presetRight = swapLeft - tileGap;
        }
    }

    const float availableW = std::max(0.0f, presetRight - brandRight - 10.0f);
    const float presetW = clampf(availableW, 0.0f, 310.0f);
    if (presetW >= 120.0f)
    {
        const float padX = 5.0f;
        const float arrowW = 24.0f;
        const float iconW = 28.0f;
        const float plusW = 28.0f;
        const float nameW = std::max(24.0f,
            presetW - (2.0f * padX + 2.0f * arrowW + iconW + plusW));

        const float presetLeft = presetRight - presetW;
        const float contentTop = tileY + 3.0f;
        const float contentBottom = tileY + tileH - 3.0f;
        const float contentH = contentBottom - contentTop;
        const float centerY = tileY + tileH * 0.5f;
        const bool stepEnabled = !presetMgr_.presets().empty();
        const bool saveEnabled = !activePresetName_.empty()
            && presetMgr_.findByName(activePresetName_) != nullptr;

        /* One shared dark field for the whole preset strip. */
        panel(dl, ImVec2(presetLeft, tileY),
              ImVec2(presetRight, tileY + tileH),
              t.bgInput, t.border, 3.0f, 1.0f);

        auto drawChevron = [&](float cx, bool left, ImU32 col) {
            const float sx = left ? 3.8f : -3.8f;
            const float ex = left ? -3.8f : 3.8f;
            dl->AddLine(ImVec2(cx + sx, centerY - 4.5f),
                        ImVec2(cx + ex, centerY), col, 1.8f);
            dl->AddLine(ImVec2(cx + ex, centerY),
                        ImVec2(cx + sx, centerY + 4.5f), col, 1.8f);
        };

        auto drawSaveGlyph = [&](float cx, ImU32 col) {
            /* Download/save glyph: down arrow into a tray. */
            dl->AddLine(ImVec2(cx, centerY - 7.0f),
                        ImVec2(cx, centerY + 2.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx - 4.0f, centerY - 2.0f),
                        ImVec2(cx, centerY + 2.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx + 4.0f, centerY - 2.0f),
                        ImVec2(cx, centerY + 2.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx - 6.0f, centerY + 4.0f),
                        ImVec2(cx - 6.0f, centerY + 8.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx - 6.0f, centerY + 8.0f),
                        ImVec2(cx + 6.0f, centerY + 8.0f), col, 1.8f);
            dl->AddLine(ImVec2(cx + 6.0f, centerY + 8.0f),
                        ImVec2(cx + 6.0f, centerY + 4.0f), col, 1.8f);
        };

        auto hoverZone = [&](const char* id, float zx, float zw,
                             bool enabled) -> bool {
            ImGui::SetCursorScreenPos(ImVec2(zx, contentTop));
            ImGui::InvisibleButton(id, ImVec2(zw, contentH));
            const bool hovered = ImGui::IsItemHovered();
            if (hovered && enabled)
                dl->AddRectFilled(ImVec2(zx + 1.0f, contentTop + 1.0f),
                                  ImVec2(zx + zw - 1.0f, contentBottom - 1.0f),
                                  t.bgHover, 2.0f);
            return hovered;
        };

        float zx = presetLeft + padX;

        const bool prevHovered = hoverZone("##presetPrev", zx, arrowW,
                                           stepEnabled);
        drawChevron(zx + arrowW * 0.5f, true,
                    (prevHovered && stepEnabled)
                        ? t.cyan
                        : (stepEnabled ? t.textSecond : ac(t.textMuted, 0.7f)));
        if (prevHovered)
            ImGui::SetTooltip("Previous preset");
        if (stepEnabled && ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            stepPreset(-1);
            requestThrottledRepaint();
        }
        zx += arrowW;

        const bool nameHovered = hoverZone("##presetName", zx, nameW, true);
        const bool dirty = isPresetDirty();
        const std::string label = activePresetName_.empty()
            ? "No Preset" : activePresetName_;
        const float maxTextW = std::max(8.0f,
            nameW - 8.0f - (dirty ? 9.0f : 0.0f));
        std::string clipped = label;
        if (textWidth(clipped.c_str(), 11.0f, uiFont()) > maxTextW)
        {
            while (!clipped.empty()
                   && textWidth((clipped + "...").c_str(), 11.0f, uiFont())
                          > maxTextW)
                clipped.pop_back();
            clipped += "...";
        }
        const float nameTextW = textWidth(clipped.c_str(), 11.0f, uiFont());
        const float groupW = nameTextW + (dirty ? 9.0f : 0.0f);
        const float groupLeft = zx + (nameW - groupW) * 0.5f;
        const float textY = tileY + (tileH - 11.0f * 1.28f) * 0.5f - 0.5f;
        dl->PushClipRect(ImVec2(zx + 3.0f, contentTop),
                         ImVec2(zx + nameW - 3.0f, contentBottom), true);
        text(dl, ImVec2(groupLeft, textY),
             activePresetName_.empty()
                 ? t.textMuted
                 : (nameHovered ? t.cyan : t.text),
             clipped.c_str(), 11.0f, uiFont());
        dl->PopClipRect();
        if (dirty)
            dl->AddCircleFilled(ImVec2(groupLeft + nameTextW + 5.0f, centerY),
                                3.0f, t.amber, 12);
        if (nameHovered)
            ImGui::SetTooltip("Open Presets");
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            openPresetsModal(false, false);
            requestThrottledRepaint();
        }
        zx += nameW;

        const bool nextHovered = hoverZone("##presetNext", zx, arrowW,
                                           stepEnabled);
        drawChevron(zx + arrowW * 0.5f, false,
                    (nextHovered && stepEnabled)
                        ? t.cyan
                        : (stepEnabled ? t.textSecond : ac(t.textMuted, 0.7f)));
        if (nextHovered)
            ImGui::SetTooltip("Next preset");
        if (stepEnabled && ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            stepPreset(1);
            requestThrottledRepaint();
        }
        zx += arrowW;

        const bool saveHovered = hoverZone("##presetSave", zx, iconW,
                                           saveEnabled);
        drawSaveGlyph(zx + iconW * 0.5f,
                      (saveHovered && saveEnabled)
                          ? t.cyan
                          : (saveEnabled ? t.textSecond : ac(t.textMuted, 0.7f)));
        if (saveHovered)
            ImGui::SetTooltip("%s", saveEnabled
                                        ? "Overwrite active preset"
                                        : "Select or create a preset first");
        if (saveEnabled && ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            saveActivePreset();
            requestThrottledRepaint();
        }
        zx += iconW;

        const bool plusHovered = hoverZone("##presetAdd", zx, plusW, true);
        {
            const float cxp = zx + plusW * 0.5f;
            const ImU32 pc = plusHovered ? t.cyan : t.textSecond;
            dl->AddLine(ImVec2(cxp - 5.5f, centerY),
                        ImVec2(cxp + 5.5f, centerY), pc, 2.6f);
            dl->AddLine(ImVec2(cxp, centerY - 5.5f),
                        ImVec2(cxp, centerY + 5.5f), pc, 2.6f);
        }
        if (plusHovered)
            ImGui::SetTooltip("Save current settings as new preset");
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
        {
            openPresetsModal(true, true);
            requestThrottledRepaint();
        }
    }

    ImGui::SetCursorScreenPos(cursorSave);
}

// ---------------------------------------------------------------------------
// Signal chain
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawChain(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgChain, t.border,
          3.0f, 1.0f);

    /* WP-99c: sieben Karten. Die Humanize-Stufe sitzt jetzt an Index 3,
     * Pitch Engine/Formant/Mix ruecken auf 4/5/6. */
    static const char* const titles[7] = {
        "1. Input & Detect", "2. Beatbox Pre", "3. Pitch & Harmony",
        "4. Humanize", "5. Pitch Engine", "6. Formant", "7. Mix & Out"
    };
    static const char* const titlesShort[7] = {
        "1. Input", "2. Beatbox", "3. Pitch", "4. Humanize",
        "5. Engine", "6. Formant", "7. Mix"
    };
    static const ImU32 colors[7] = {
        IM_COL32(0x22, 0xD3, 0xEE, 255), IM_COL32(0xF5, 0x9E, 0x0B, 255),
        IM_COL32(0x34, 0xD3, 0x99, 255), IM_COL32(0xF5, 0x9E, 0x0B, 255),
        IM_COL32(0x22, 0xD3, 0xEE, 255), IM_COL32(0xD9, 0x46, 0xEF, 255),
        IM_COL32(0x34, 0xD3, 0x99, 255)
    };
    static const int targets[7] = {
        DeckDetection, DeckFormant, DeckVoices, DeckHumanize,
        DeckEngine, DeckFormant, DeckVoices
    };

    const float gap = 6.0f;
    const float innerW = size.x - 12.0f;
    const float minCardW = 136.0f;
    const float needW = 7.0f * minCardW + 6.0f * gap;
    const bool scrollStrip = (innerW < needW);
    const float cardW = scrollStrip ? minCardW
                                    : (innerW - 6.0f * gap) / 7.0f;
    const bool compactChain = scrollStrip || (size.x < 900.0f);

    /* At normal desktop widths all seven cards fit without a scrollbar. On
     * narrow windows the same cards become a crisp horizontal scroll strip
     * (vertical wheel is converted to horizontal scrolling). */
    ImVec2 origin;
    if (scrollStrip)
    {
        ImGui::SetCursorScreenPos(pos);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::BeginChild("##signalChainScroll", ImVec2(size.x, size.y), false,
                          ImGuiWindowFlags_HorizontalScrollbar
                              | ImGuiWindowFlags_NoBackground);
        ImGui::PopStyleVar();
        dl = ImGui::GetWindowDrawList();
        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows))
        {
            const float wheel = ImGui::GetIO().MouseWheel;
            if (wheel != 0.0f)
                ImGui::SetScrollX(ImGui::GetScrollX() - wheel * 48.0f);
        }
        ImGui::SetCursorPos(ImVec2(6.0f, 6.0f));
        origin = ImGui::GetCursorScreenPos();
    }
    else
    {
        ImGui::SetCursorScreenPos(ImVec2(pos.x + 6.0f, pos.y + 6.0f));
        origin = ImGui::GetCursorScreenPos();
    }
    const float cardH = size.y - 12.0f
        - (scrollStrip ? ImGui::GetStyle().ScrollbarSize : 0.0f);

    const double humAmt = values[PL_PARAM_HUMANIZE_AMOUNT];
    if (humAmt > 0.5)
        humanizeLastNonZero_ = static_cast<float>(humAmt);

    char v0[32], s0[64], v1[32], s1[64], v2[40], s2[64], v3[40], s3[64];
    char v4[40], s4[64], v5[40], s5[64], v6[32], s6[64];
    char nm[8];

    if (haveUi_ && ui_.voiced)
    {
        noteName(ui_.note, nm, sizeof(nm));
        std::snprintf(v0, sizeof(v0), "%s · %.1f Hz", nm, ui_.f0);
        std::snprintf(s0, sizeof(s0), "conf %.2f · voiced · %+.1f ct",
                      ui_.confidence, ui_.cents);
    }
    else
    {
        std::snprintf(v0, sizeof(v0), "- . -");
        std::snprintf(s0, sizeof(s0), "conf %.2f · unvoiced",
                      haveUi_ ? ui_.confidence : 0.0f);
    }

    {
        const int bb = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
        const char* name = choiceLabel(PL_PARAM_BEATBOX_BYPASS);
        const double addMs = (bb > 0) ? (1000.0
            * pl_beatbox_sep_nominal_latency(vizSampleRate()) / vizSampleRate()) : 0.0;
        std::snprintf(v1, sizeof(v1), "%s", name);
        if (bb > 0)
            std::snprintf(s1, sizeof(s1), "+%.1f ms · active", addMs);
        else
            std::snprintf(s1, sizeof(s1), "0 ms · bypassed");
    }

    {
        const int src = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        const char* srcName = choiceLabel(PL_PARAM_PITCH_SOURCE);
        const int maxV = static_cast<int>(values[PL_PARAM_MAX_VOICES] + 0.5f);
        const int act = haveUi_ ? ui_.activeVoices : 0;
        /* WP-100: kompakter Unison-Tag fuer Karte 3. */
        const int uMode =
            static_cast<int>(values[PL_PARAM_VOICE_UNISON] + 0.5f);
        char uTag[12];
        uTag[0] = '\0';
        if (uMode > 0 && src >= 2 && src <= 5)
            std::snprintf(uTag, sizeof(uTag), (uMode == PL_UNISON_FILL)
                              ? " \xc2\xb7 Fill" : " \xc2\xb7 %dx", uMode + 1);
        if (src == 5)
        {
            PL_ChordInfo ci {};
            char sym[24];
            ci.valid = haveUi_ && ui_.harmonyMask != 0 && ui_.chordRootPc >= 0;
            ci.held = haveUi_ ? ui_.chordHeld : 0;
            ci.rootPc = haveUi_ ? ui_.chordRootPc : -1;
            ci.bassPc = haveUi_ ? ui_.chordBassPc : -1;
            ci.quality = haveUi_ ? static_cast<PL_ChordQuality>(ui_.chordQuality)
                                 : PL_CHORD_NONE;
            ci.pcMask = haveUi_ ? ui_.harmonyMask : 0;
            pl_chord_format_name(&ci, sym, sizeof(sym));
            if (sym[0] == '\0')
                std::snprintf(sym, sizeof(sym), "Wait");
            std::snprintf(v2, sizeof(v2), "Chord · %s · %d/%d", sym, act, maxV);
            std::snprintf(s2, sizeof(s2), "%s · Hold %s%s",
                          choiceLabel(PL_PARAM_HARMONY_VOICING),
                          (values[PL_PARAM_HARMONY_CHORD_HOLD] > 0.5f)
                              ? "ON" : "OFF", uTag);
        }
        else if (src == 4)
        {
            std::snprintf(v2, sizeof(v2), "Scale · %s %s · %d/%d",
                          choiceLabel(PL_PARAM_HARMONY_KEY),
                          choiceLabel(PL_PARAM_HARMONY_SCALE), act, maxV);
            std::snprintf(s2, sizeof(s2), "%s · Glide %d ms%s",
                          choiceLabel(PL_PARAM_HARMONY_VOICING),
                          static_cast<int>(values[PL_PARAM_GLIDE_MS] + 0.5f),
                          uTag);
        }
        else
        {
            /* WP-99b: Fixed Stack ist ebenfalls mehrstimmig. WP-100: MIDI Mono
             * zeigt mit aktivem Unison den echten Stimmenzaehler statt "1/1". */
            const bool multiVoice = (src == 3 || src == PL_SRC_FIXED_STACK
                                     || (src == 2 && uMode > 0));
            const char* modeName = srcName;
            if (compactChain && src == 2) modeName = "Mono";
            else if (compactChain && src == 3) modeName = "Poly";
            std::snprintf(v2, sizeof(v2), "%s · %d/%d%s", modeName,
                          multiVoice ? act : (act > 0 ? 1 : 0),
                          multiVoice ? maxV : 1,
                          (src == 2 || src == 3) ? uTag : "");
            std::snprintf(s2, sizeof(s2), "Factor %.3fx · Glide %d ms",
                          haveUi_ ? ui_.effectiveFactor : 1.0f,
                          static_cast<int>(values[PL_PARAM_GLIDE_MS] + 0.5f));
        }
    }

    {
        /* WP-99c: Humanize-Karte mit Schnell-Aus/Ein und kompakter
         * Zusammenfassung von Formant Spread und Attack Retrigger. */
        const double fmtPct = values[PL_PARAM_HUMANIZE_FORMANT_SPREAD];
        const double retrigMs = values[PL_PARAM_HUMANIZE_RETRIGGER_MS];
        if (humAmt > 0.5)
        {
            std::snprintf(v3, sizeof(v3), "%.0f %%", humAmt);
            if (retrigMs > 0.5)
                std::snprintf(s3, sizeof(s3), "Fmt %.0f%% · %.0f ms",
                              fmtPct, retrigMs);
            else
                std::snprintf(s3, sizeof(s3), "Fmt %.0f%% · %.0f/%.0f",
                              fmtPct, values[PL_PARAM_HUMANIZE_TIMING_MS],
                              values[PL_PARAM_HUMANIZE_DETUNE_CENTS]);
        }
        else
        {
            std::snprintf(v3, sizeof(v3), "Off");
            std::snprintf(s3, sizeof(s3), "Bypassed");
        }
    }

    {
        const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
        const char* name = choiceLabel(PL_PARAM_ENGINE_MOTOR);
        std::snprintf(v4, sizeof(v4), "%s", name);
        if (motor == 4)
        {
            const int f = static_cast<int>(values[PL_PARAM_FFT_SIZE] + 0.5f);
            const int n = 1024 << (f < 0 ? 0 : (f > 3 ? 3 : f));
            std::snprintf(s4, sizeof(s4), "N=%d · Split %.0f Hz", n,
                          values[PL_PARAM_MULTIRES_SPLIT_HZ]);
        }
        else if (motor == 2)
            std::snprintf(s4, sizeof(s4), "Window %.0f ms",
                          values[PL_PARAM_PSYNC_WINDOW_MS]);
        else if (motor == 0)
        {
            const int f = static_cast<int>(values[PL_PARAM_FFT_SIZE] + 0.5f);
            std::snprintf(s4, sizeof(s4), "N=%d · OS %dx", 1024 << (f < 0 ? 0 : (f > 3 ? 3 : f)),
                          (values[PL_PARAM_OVERSAMPLING] > 0.5f) ? 8 : 4);
        }
        else
            std::snprintf(s4, sizeof(s4), "Time-domain");
    }

    {
        const int fm = static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
        const char* mode = choiceLabel(PL_PARAM_FORMANT_MODE);
        std::snprintf(v5, sizeof(v5), "%s", mode);
        if (fm == 0)
            std::snprintf(s5, sizeof(s5), "Bypassed");
        else
        {
            const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
            const char* model = (motor == 0) ? "Cepstrum"
                                             : choiceLabel(PL_PARAM_FORMANT_MODEL);
            std::snprintf(s5, sizeof(s5), "Lock %d%% · Depth %d%% · %s",
                          static_cast<int>(values[PL_PARAM_FORMANT_SHIFT] + 0.5f),
                          static_cast<int>(values[PL_PARAM_FORMANT_MIX] + 0.5f), model);
        }
    }

    {
        const double wet = values[PL_PARAM_DRY_WET];
        std::snprintf(v6, sizeof(v6), "%.1f%% Wet", wet);
        std::snprintf(s6, sizeof(s6), "%s · Spread %.0f%%",
                      choiceLabel(PL_PARAM_VOICE_MIX), values[PL_PARAM_SPREAD]);
    }

    const char* vals[7] = { v0, v1, v2, v3, v4, v5, v6 };
    const char* subs[7] = { s0, s1, s2, s3, s4, s5, s6 };

    for (int i = 0; i < 7; ++i)
    {
        const ImVec2 pmin(origin.x + static_cast<float>(i) * (cardW + gap),
                          origin.y);
        const ImVec2 pmax(pmin.x + cardW, pmin.y + cardH);
        const bool active = (chainActive_ == i);
        dl->AddRectFilled(pmin, pmax, active ? t.bgElevated : t.bgPanel, 3.0f);
        dl->AddRect(pmin, pmax, active ? colors[i] : t.border, 3.0f, 0, 1.0f);
        if (active)
            dl->AddRectFilled(ImVec2(pmin.x, pmin.y), ImVec2(pmax.x, pmin.y + 2.0f),
                              colors[i]);

        const bool hasToggle = (i == 1 || i == 3 || i == 5);
        const ImVec2 togSize(42.0f, 18.0f);
        const ImVec2 togMin(pmax.x - 10.0f - togSize.x, pmin.y + 8.0f);

        /* Uniform inner padding; the right inset keeps text clear of the
         * border and, for cards 1/3/5, of the toggle badge. */
        const float clipRight = hasToggle ? (togMin.x - 6.0f) : (pmax.x - 10.0f);
        dl->PushClipRect(ImVec2(pmin.x + 2.0f, pmin.y + 2.0f),
                         ImVec2(clipRight, pmax.y - 4.0f), true);
        led(dl, ImVec2(pmin.x + 13.0f, pmin.y + 14.0f), 2.8f, colors[i], true);
        text(dl, ImVec2(pmin.x + 21.0f, pmin.y + 8.0f), t.textSecond,
             compactChain ? titlesShort[i] : titles[i], 10.0f);

        text(dl, ImVec2(pmin.x + 10.0f, pmin.y + 27.0f), colors[i], vals[i],
             11.0f, monoFont());
        if (!compactChain)
            text(dl, ImVec2(pmin.x + 10.0f, pmin.y + 46.0f), t.textMuted, subs[i],
                 9.0f, monoFont());
        dl->PopClipRect();
        const bool overToggle = hasToggle
            && ImGui::IsMouseHoveringRect(togMin,
                   ImVec2(togMin.x + togSize.x, togMin.y + togSize.y));

        ImGui::PushID(i);

        /* If the pointer is over the quick toggle, do not submit the card
         * button on the press frame. Otherwise the full-card InvisibleButton
         * becomes the active item and the toggle never receives the click. */
        bool hovered = false;
        bool cardClicked = false;
        if (!(overToggle && ImGui::IsMouseClicked(ImGuiMouseButton_Left)))
        {
            ImGui::SetCursorScreenPos(pmin);
            ImGui::InvisibleButton("##card", ImVec2(cardW, cardH));
            hovered = ImGui::IsItemHovered();
            cardClicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
        }
        if (hovered && !active)
            dl->AddRect(pmin, pmax, t.borderStrong, 3.0f, 0, 1.0f);

        bool toggleClicked = false;
        if (i == 1)
        {
            const bool on = values[PL_PARAM_BEATBOX_BYPASS] > 0.5f;
            toggleClicked = segButton(dl, "##bbTog", togMin, togSize,
                on ? "ON" : "OFF", on, theme().amber);
            if (toggleClicked)
                setParamValue(PL_PARAM_BEATBOX_BYPASS, on ? 0.0f : 1.0f);
        }
        else if (i == 3)
        {
            const bool on = values[PL_PARAM_HUMANIZE_AMOUNT] > 0.5f;
            toggleClicked = segButton(dl, "##humTog", togMin, togSize,
                on ? "ON" : "OFF", on, theme().amber);
            if (toggleClicked)
            {
                if (on)
                    setParamValue(PL_PARAM_HUMANIZE_AMOUNT, 0.0f);
                else
                    setParamValue(PL_PARAM_HUMANIZE_AMOUNT,
                                  (humanizeLastNonZero_ > 0.5f)
                                      ? humanizeLastNonZero_ : 50.0f);
            }
        }
        else if (i == 5)
        {
            const bool on = values[PL_PARAM_FORMANT_MODE] > 0.5f;
            toggleClicked = segButton(dl, "##fmTog", togMin, togSize,
                on ? "ON" : "OFF", on, theme().violet);
            if (toggleClicked)
                setParamValue(PL_PARAM_FORMANT_MODE, on ? 0.0f : 1.0f);
        }
        ImGui::PopID();

        if (cardClicked && !toggleClicked)
        {
            const int srcNow =
                static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
            const bool harmonyMode = (srcNow == 4 || srcNow == 5
                                      || srcNow == PL_SRC_FIXED_STACK);
            deckTab_ = (i == 2 && harmonyMode) ? DeckHarmony : targets[i];
            chainActive_ = i;
            deckCollapsed_ = false;
        }
    }

    if (scrollStrip)
        ImGui::EndChild();
}

// ---------------------------------------------------------------------------
// Quick bar
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawQuickBar(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgPanel, t.border,
          3.0f, 1.0f);

    const float kPadX = kBandPadX;
    const float kSepPad = 12.0f;
    const float avail = size.x - 2.0f * kPadX - 5.0f * (2.0f * kSepPad);
    const bool narrow = size.x < 950.0f;
    float x = pos.x + kPadX;
    const float y = pos.y + 10.0f;
    const float ctrlY = pos.y + 34.0f;
    const float ctrlH = 28.0f;
    const float labelSize = narrow ? 10.5f : 11.0f;

    auto sep = [&]() {
        const float sx = x + kSepPad;
        dl->AddLine(ImVec2(sx, pos.y + 10.0f), ImVec2(sx, pos.y + size.y - 10.0f),
                    t.border, 1.0f);
        x += 2.0f * kSepPad;
    };

    auto labelWithHelp = [&](const char* label, const char* id, int helpParam,
                             const char* titleOverride) {
        text(dl, ImVec2(x, y), t.textSecond, label, labelSize);
        const float lw = textWidth(label, labelSize);
        const PL_ParamDesc* hd = pl_params_at(helpParam);
        const RichHelpText rh = paramHelpText(helpParam);
        char meta[192];
        buildParamMeta(helpParam, false, meta, sizeof(meta));
        helpDotRich(id, ImVec2(x + lw + 4.0f, y - 1.0f),
                    (titleOverride != nullptr) ? titleOverride
                                               : ((hd != nullptr) ? hd->label : ""),
                    rh.summary, rh.detail, meta, t.cyan);
    };

    /* Pitch Mode: dropdown straight from the descriptor (Free, Sidechain,
     * MIDI Mono, MIDI Poly, Scale). Matches the neighbouring engine/beatbox
     * combos and scales cleanly to a future MIDI Chord entry. */
    {
        const float w = avail * 0.20f;
        labelWithHelp("PITCH MODE", "qbHelpSource", PL_PARAM_PITCH_SOURCE,
                      nullptr);
        const PL_ParamDesc* d = pl_params_at(PL_PARAM_PITCH_SOURCE);
        int cur = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        if (d != nullptr)
        {
            if (cur < 0) cur = 0;
            if (cur >= d->nChoices) cur = d->nChoices - 1;
            ImGui::SetCursorScreenPos(ImVec2(x, ctrlY));
            ImGui::SetNextItemWidth(w);
            if (ImGui::Combo("##qbSource", &cur, d->choices, d->nChoices))
                setParamValue(PL_PARAM_PITCH_SOURCE, static_cast<float>(cur));
        }
        x += w;
    }
    sep();

    /* Pitch / Offset knob with readout beside it. */
    {
        const float w = avail * 0.15f;
        const int src = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        labelWithHelp((src == 0) ? "PITCH" : "OFFSET", "qbHelpPitch",
                      PL_PARAM_PITCH_SEMITONES, nullptr);
        float v = values[PL_PARAM_PITCH_SEMITONES];
        char val[24];
        std::snprintf(val, sizeof(val), narrow ? "%+.2f" : "%+.2f st", v);
        const float r = clampf(w * 0.16f, 15.0f, 18.0f);
        const float cy = ctrlY + ctrlH * 0.5f;
        bool began = false, ended = false;
        const bool kc = knob("qbPitch", ImVec2(x + r + 2.0f, cy), r, &v,
                             -24.0f, 24.0f, 0.01f, 0.0f, true, t.cyan,
                             nullptr, nullptr, true, &began, &ended);
        text(dl, ImVec2(x + 2.0f * r + 8.0f, cy - 7.0f), t.text, val, 10.5f,
             monoFont());
        if (began)
            beginParamEdit(PL_PARAM_PITCH_SEMITONES);
        if (kc)
            setParamValue(PL_PARAM_PITCH_SEMITONES, v);
        if (ended)
            endParamEdit(PL_PARAM_PITCH_SEMITONES);
        x += w;
    }
    sep();

    /* Engine motor. */
    {
        const float w = avail * 0.16f;
        labelWithHelp(narrow ? "ENGINE" : "PITCH ENGINE", "qbHelpEngine",
                      PL_PARAM_ENGINE_MOTOR, nullptr);
        const PL_ParamDesc* d = pl_params_at(PL_PARAM_ENGINE_MOTOR);
        int cur = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
        ImGui::SetCursorScreenPos(ImVec2(x, ctrlY));
        ImGui::SetNextItemWidth(w);
        if (d != nullptr && ImGui::Combo("##qbEngine", &cur, d->choices,
                                         d->nChoices))
            setParamValue(PL_PARAM_ENGINE_MOTOR, static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Formant: three equal cells filling the column. */
    {
        const float w = avail * 0.18f;
        labelWithHelp("FORMANT", "qbHelpFormant", PL_PARAM_FORMANT_MODE,
                      nullptr);
        if (!narrow)
        {
            const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
            const char* model = (motor == 0) ? "Cepstrum"
                                             : choiceLabel(PL_PARAM_FORMANT_MODEL);
            textRight(dl, ImVec2(x + w, y), t.violet, model, 9.5f, monoFont());
        }
        int cur = static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
        if (cur < 0) cur = 0;
        if (cur > 2) cur = 2;
        static const char* const qbFormant[3] = { "Off", "Pres.", "Flat." };
        if (segmented("qbFormant", ImVec2(x, ctrlY),
                      ImVec2(w, ctrlH), qbFormant, 3, &cur, t.violet))
            setParamValue(PL_PARAM_FORMANT_MODE, static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Beatbox bypass. */
    {
        const float w = avail * 0.16f;
        labelWithHelp(narrow ? "BEATBOX" : "BEATBOX BYPASS", "qbHelpBeatbox",
                      PL_PARAM_BEATBOX_BYPASS, nullptr);
        const PL_ParamDesc* d = pl_params_at(PL_PARAM_BEATBOX_BYPASS);
        int cur = static_cast<int>(values[PL_PARAM_BEATBOX_BYPASS] + 0.5f);
        ImGui::SetCursorScreenPos(ImVec2(x, ctrlY));
        ImGui::SetNextItemWidth(w);
        if (d != nullptr && ImGui::Combo("##qbBeatbox", &cur, d->choices,
                                         d->nChoices))
            setParamValue(PL_PARAM_BEATBOX_BYPASS, static_cast<float>(cur));
        x += w;
    }
    sep();

    /* Dry/Wet knob with readout beside it. */
    {
        const float w = avail * 0.15f;
        labelWithHelp("DRY/WET", "qbHelpDryWet", PL_PARAM_DRY_WET, nullptr);
        float v = values[PL_PARAM_DRY_WET];
        char val[24];
        std::snprintf(val, sizeof(val), "%.1f %%", v);
        const float r = clampf(w * 0.16f, 15.0f, 18.0f);
        const float cy = ctrlY + ctrlH * 0.5f;
        bool began = false, ended = false;
        const bool kc = knob("qbDryWet", ImVec2(x + r + 2.0f, cy), r, &v,
                             0.0f, 100.0f, 0.1f, 100.0f, false, t.emerald,
                             nullptr, nullptr, true, &began, &ended);
        text(dl, ImVec2(x + 2.0f * r + 8.0f, cy - 7.0f), t.text, val, 10.5f,
             monoFont());
        if (began)
            beginParamEdit(PL_PARAM_DRY_WET);
        if (kc)
            setParamValue(PL_PARAM_DRY_WET, v);
        if (ended)
            endParamEdit(PL_PARAM_DRY_WET);
        x += w;
    }
}

// ---------------------------------------------------------------------------
// Deck
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawDeck(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    panel(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), t.bgPanel, t.border,
          3.0f, 1.0f);

    static const char* const tabs[DeckCount] = {
        "Engine", "Formant & Beatbox", "Harmony", "Humanize", "Voices & Mix",
        "MIDI & Expr", "Detection"
    };
    static const char* const tabsShort[DeckCount] = {
        "Engine", "Formant", "Harmony", "Human.", "Voices", "MIDI", "Detect"
    };
    const bool narrow = size.x < 980.0f;

    float x = pos.x + kBandPadX;
    const float ty = pos.y + 8.0f;
    ImGui::PushID("deckTabs");
    for (int i = 0; i < DeckCount; ++i)
    {
        const char* const label = narrow ? tabsShort[i] : tabs[i];
        const float w = textWidth(label, narrow ? 10.0f : 11.0f)
                      + (narrow ? 12.0f : 18.0f);
        ImGui::PushID(i);
        /* Active tab click toggles the deck; a different tab re-opens it. */
        if (segButton(dl, "##dt", ImVec2(x, ty), ImVec2(w, 26.0f), label,
                      deckTab_ == i,
                      (deckCollapsed_ && deckTab_ == i) ? ac(t.cyan, 0.55f)
                                                        : t.cyan))
        {
            if (deckTab_ == i)
                deckCollapsed_ = !deckCollapsed_;
            else
            {
                deckTab_ = i;
                deckCollapsed_ = false;
            }
            helpTab_ = i;
        }
        ImGui::PopID();
        x += w + 2.0f;
    }
    ImGui::PopID();

    /* Right-aligned utility buttons: collapse chevron, matrix, help. */
    {
        char help[64];
        if (narrow)
            std::snprintf(help, sizeof(help), "? Help");
        else
            std::snprintf(help, sizeof(help), "? Help: %s", tabName(deckTab_));
        char matrixLabel[64];
        if (narrow)
            std::snprintf(matrixLabel, sizeof(matrixLabel), "Params (%d)",
                          PL_PARAM_COUNT);
        else
            std::snprintf(matrixLabel, sizeof(matrixLabel),
                          "   Parameter Matrix (%d)", PL_PARAM_COUNT);
        const float iconW = narrow ? 0.0f : 18.0f;
        const float hw = textWidth(help, 10.5f) + 16.0f;
        const float mw = textWidth(matrixLabel, 10.5f, monoFont()) + 16.0f
                       + iconW;

        ImGui::PushID("deckUtils");

        /* Dedicated collapse/expand button with a vector chevron. */
        {
            const ImVec2 cmin(pos.x + size.x - kBandPadX - 28.0f, ty);
            const ImVec2 csz(28.0f, 26.0f);
            ImGui::SetCursorScreenPos(cmin);
            ImGui::InvisibleButton("##deckCollapse", csz);
            const bool chevHover = ImGui::IsItemHovered();
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
                deckCollapsed_ = !deckCollapsed_;
            if (chevHover)
                ImGui::SetTooltip("%s", deckCollapsed_
                                            ? "Expand parameter deck"
                                            : "Collapse parameter deck");

            const ImVec2 cmax(cmin.x + csz.x, cmin.y + csz.y);
            panel(dl, cmin, cmax, chevHover ? t.bgHover : t.bgInput,
                  chevHover ? t.borderStrong : t.border, 2.0f, 1.0f);
            const float cx = cmin.x + csz.x * 0.5f;
            const float cy = cmin.y + csz.y * 0.5f;
            const ImU32 cc = chevHover ? t.cyan : t.textSecond;
            if (deckCollapsed_)
            {
                dl->AddLine(ImVec2(cx - 4.5f, cy + 3.0f),
                            ImVec2(cx, cy - 3.0f), cc, 1.8f);
                dl->AddLine(ImVec2(cx, cy - 3.0f),
                            ImVec2(cx + 4.5f, cy + 3.0f), cc, 1.8f);
            }
            else
            {
                dl->AddLine(ImVec2(cx - 4.5f, cy - 3.0f),
                            ImVec2(cx, cy + 3.0f), cc, 1.8f);
                dl->AddLine(ImVec2(cx, cy + 3.0f),
                            ImVec2(cx + 4.5f, cy - 3.0f), cc, 1.8f);
            }
        }

        float bx = pos.x + size.x - kBandPadX - 28.0f - 6.0f - mw;
        if (segButton(dl, "##matrix", ImVec2(bx, ty), ImVec2(mw, 26.0f),
                      matrixLabel, false, t.cyan))
        {
            matrixOpen_ = true;
            matrixJustOpened_ = true;
        }
        if (!narrow)
        {
            const float ix = bx + 8.0f;
            const float iy = ty + 13.0f;
            for (int l = -1; l <= 1; ++l)
                dl->AddLine(ImVec2(ix, iy + l * 4.0f),
                            ImVec2(ix + 10.0f, iy + l * 4.0f),
                            t.textSecond, 1.2f);
        }
        bx -= hw + 6.0f;
        if (segButton(dl, "##help", ImVec2(bx, ty), ImVec2(hw, 26.0f), help,
                      false, t.cyan))
        {
            helpTab_ = deckTab_;
            helpOpen_ = true;
            helpJustOpened_ = true;
        }
        ImGui::PopID();
    }

    /* Collapsed: only the tab strip stays, the stage already took the room. */
    if (deckCollapsed_)
        return;

    /* Subtle divider under the deck tab strip. */
    dl->AddLine(ImVec2(pos.x + 1.0f, pos.y + 41.0f),
                ImVec2(pos.x + size.x - 1.0f, pos.y + 41.0f),
                ac(t.border, 0.7f), 1.0f);

    const ImVec2 content(pos.x + kBandPadX, pos.y + 50.0f);
    const ImVec2 csize(size.x - 2.0f * kBandPadX, size.y - 62.0f);
    if (csize.y < 30.0f)
        return;
    drawDeckTabContent(content, csize);
}

float PitchLabDpfUI::cardContentWidth() const
{
    /* Identical 14 px inner margins on both sides of every deck card; also
     * respects a scrollbar when the window is shrunk. */
    return std::max(120.0f, ImGui::GetContentRegionAvail().x);
}

void PitchLabDpfUI::drawDeckTabContent(ImVec2 pos, ImVec2 size)
{
    const Theme& t = theme();
    const float gap = 10.0f;

    if (deckTab_ == DeckEngine)
    {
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
                const int nfft = 1024 << (fftChoice < 0 ? 0 : (fftChoice > 3 ? 3 : fftChoice));
                int nActive = nfft;
                if (motor == 4)
                {
                    const int sc = static_cast<int>(values[PL_PARAM_MULTIRES_SHORT_FFT] + 0.5f);
                    nActive = (sc == 0) ? ((sr > 50000.0) ? 2048 : 1024) : (512 << (sc - 1));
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
                    int cur = (plugin != nullptr) ? plugin->uiPhaseLock() : 1;
                    if (segmented("##phase", ImVec2(controlX, rowPos.y),
                                  ImVec2(controlW, 26.0f), items, 3,
                                  &cur, t.cyan))
                    {
                        if (plugin != nullptr) plugin->uiSetPhaseLock(cur);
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
                        setParamValue(PL_PARAM_FFT_SIZE, 2.0f);
                        setParamValue(PL_PARAM_MULTIRES_SHORT_FFT, 0.0f);
                        setParamValue(PL_PARAM_MULTIRES_SPLIT_HZ, 1400.0f);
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

    const float w1 = (size.x - gap) * 0.5f;
    const float w2 = size.x - w1 - gap;
    const ImVec2 p2(pos.x + w1 + gap, pos.y);

    if (deckTab_ == DeckFormant)
    {
        const int motor = static_cast<int>(
            values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
        if (beginCard("##fmA", pos, ImVec2(w1, size.y), "Formant Stage", t.violet,
                      (motor == 0) ? "Cepstrum" : "Shared LPC / NN", t.violet))
        {
            const float cw = cardContentWidth();
            drawLabeledSegmented("Formant Mode", PL_PARAM_FORMANT_MODE, t.violet, cw);
            drawLabeledCombo("Formant Model", PL_PARAM_FORMANT_MODEL, t.violet, cw);
            drawLabeledSlider("Formant Shift", PL_PARAM_FORMANT_SHIFT, t.violet,
                              cw, "%.0f %%");
            drawLabeledSlider("Formant Depth", PL_PARAM_FORMANT_MIX, t.violet,
                              cw, "%.0f %%");
            drawLabeledSlider("LPC Order", PL_PARAM_LPC_ORDER, t.violet, cw);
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

    if (deckTab_ == DeckHarmony)
    {
        const int srcNow = static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        const bool scaleMode = (srcNow == 4);
        const bool chordMode = (srcNow == 5);
        const bool stackMode = (srcNow == PL_SRC_FIXED_STACK);
        const bool harmonyActive = scaleMode || chordMode;
        const bool compactCard = (size.y < 190.0f);
        const int keyNow = static_cast<int>(values[PL_PARAM_HARMONY_KEY] + 0.5f);
        const int scaleNow = static_cast<int>(values[PL_PARAM_HARMONY_SCALE] + 0.5f);
        const uint16_t mask = pl_harmony_scale_mask(
            keyNow, static_cast<PL_HarmonyScale>(scaleNow));

        /* WP-99: Pitch Mode = Fixed Stack. Das Harmony-Deck wird zur
         * Stapel-Ansicht: fuenf Ein-Klick-Presets, Fill-Schalter, Live-
         * Stimmenanzeige und ein kompaktes 2x4-Slot-Raster. */
        if (stackMode)
        {
            static const int kStackPresets[5][PL_STACK_MAX_SLOTS] = {
                {   0, -25, -25, -25, -25, -25, -25, -25 }, /* Unison  */
                { -12,   0,  12, -25, -25, -25, -25, -25 }, /* Octaver */
                { -12,   0,   7,  12, -25, -25, -25, -25 }, /* Power   */
                { -12,   0,   7,  12,  19,  24, -25, -25 }, /* Organ   */
                {   0, -25, -25, -25, -25, -25, -25, -25 }  /* Clear   */
            };
            static const int kStackPresetFill[5] = { 1, 0, 0, 0, 0 };
            static const char* const kStackPresetNames[5] = {
                "Unison", "Octaver", "Power", "Organ", "Clear"
            };
            const bool fillOn = values[PL_PARAM_STACK_FILL] > 0.5f;
            const int maxV = clampi(static_cast<int>(
                std::lround(values[PL_PARAM_MAX_VOICES])), 1, PL_MAX_VOICES);
            int offsets[PL_STACK_MAX_SLOTS];
            int activeOffsets[PL_STACK_MAX_SLOTS];
            int nAct = 0;
            int nOut;
            for (int i = 0; i < PL_STACK_MAX_SLOTS; ++i)
                offsets[i] = static_cast<int>(
                    std::lround(values[PL_PARAM_STACK_SLOT_1 + i]));
            for (int i = 0; i < PL_STACK_MAX_SLOTS; ++i)
                if (offsets[i] > PL_STACK_SLOT_OFF)
                    activeOffsets[nAct++] = offsets[i];
            nOut = (nAct == 0) ? 0
                               : (fillOn ? maxV : std::min(nAct, maxV));

            if (beginCard("##hmA", pos, ImVec2(w1, size.y),
                          "FIXED STACK & PRESETS", t.emerald, "ACTIVE",
                          t.emerald))
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float cw = cardContentWidth();

                /* Fuenf Schnell-Presets: reine UI-Kurzwege (setzen alle acht
                 * Slots plus Fill), keine Host-Parameter. */
                {
                    const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                    const float pad = 4.0f;
                    const float bw = (cw - 4.0f * pad) / 5.0f;
                    ImGui::PushID("stackPresets");
                    for (int i = 0; i < 5; ++i)
                    {
                        ImGui::PushID(i);
                        const ImVec2 bp(
                            rowPos.x + static_cast<float>(i) * (bw + pad),
                            rowPos.y);
                        if (segButton(dl, "##p", bp, ImVec2(bw, 22.0f),
                                      kStackPresetNames[i], false, t.emerald))
                        {
                            for (int k = 0; k < PL_STACK_MAX_SLOTS; ++k)
                                setParamValue(PL_PARAM_STACK_SLOT_1 + k,
                                    static_cast<float>(kStackPresets[i][k]));
                            setParamValue(PL_PARAM_STACK_FILL,
                                          kStackPresetFill[i] ? 1.0f : 0.0f);
                        }
                        ImGui::PopID();
                    }
                    ImGui::PopID();
                    ImGui::SetCursorScreenPos(
                        ImVec2(rowPos.x, rowPos.y + 26.0f));
                }

                drawParamControl(PL_PARAM_STACK_FILL, t.emerald, cw);

                /* Live-Stimmenanzeige: dieselbe Zaehllogik wie der
                 * Audio-Thread (Fill-Repeat bzw. min(Slots, Max Voices)). */
                {
                    char line[192];
                    if (nAct == 0)
                    {
                        std::snprintf(line, sizeof(line),
                                      "All slots Off (wet silent)");
                    }
                    else if (nAct == 1)
                    {
                        char off[16];
                        stackSlotLabel(offsets[0], off, sizeof(off));
                        std::snprintf(line, sizeof(line),
                                      "Active: %d / %d voices "
                                      "(Fill from 1 slot: %s)",
                                      nOut, maxV, off);
                    }
                    else
                    {
                        /* Nur die tatsaechlich klingenden Slots listen: bei
                         * Fill zyklisch bis nOut, sonst die ersten nOut. */
                        char list[96];
                        size_t used = 0;
                        int shown = 0;
                        list[0] = '\0';
                        for (int i = 0; i < nOut && shown < PL_STACK_MAX_SLOTS;
                             ++i)
                        {
                            char one[16];
                            const int st = fillOn
                                ? activeOffsets[i % nAct] : activeOffsets[i];
                            stackSlotLabel(st, one, sizeof(one));
                            const char* sep = (used > 0) ? ", " : "";
                            std::snprintf(list + used, sizeof(list) - used,
                                          "%s%s", sep, one);
                            used = std::strlen(list);
                            ++shown;
                            if (used + 16 >= sizeof(list))
                                break;
                        }
                        std::snprintf(line, sizeof(line),
                                      "Active: %d / %d voices (%s)",
                                      nOut, maxV, list);
                    }
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
                    ImGui::TextColored(toVec4((nAct > 0) ? t.emerald
                                                         : t.textMuted),
                                       "%s", line);
                    ImGui::TextColored(toVec4(t.textMuted),
                        "0 ms extra sync - combine with Humanize, Formant "
                        "Spread & Stereo Spread");
                    ImGui::PopTextWrapPos();
                }
            }
            endCard();

            if (beginCard("##hmB", p2, ImVec2(w2, size.y),
                          "VOICE OFFSETS (-24..+24 st)", t.emerald, nullptr,
                          t.emerald))
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float cw = cardContentWidth();
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                /* WP-99b: Acht gestapelte Zeilen brauchen 166 px. Bei kurzen
                 * Karten (z. B. 760x640) bleibt dafuer kein Platz; dann
                 * automatisch 2 Spalten x 4 Zeilen (97 px) - ohne Scrollbalken
                 * und ohne Clipping. */
                const float availH = ImGui::GetContentRegionAvail().y;
                const bool compactCard = (availH < 190.0f);

                const float toggleW = 30.0f;
                const float valueW  = 42.0f;
                const float inGap   = 4.0f;
                const float rowH    = compactCard ? 22.0f : 19.0f;
                const float rowGap  = compactCard ? 3.0f : 2.0f;
                const float colGap  = 8.0f;
                const int   rows    = compactCard ? 4 : PL_STACK_MAX_SLOTS;
                const float rowW    = compactCard
                    ? (cw - colGap) * 0.5f : cw;
                const ImGuiIO& io = ImGui::GetIO();
                const bool anyPopup = ImGui::IsPopupOpen(
                    nullptr, ImGuiPopupFlags_AnyPopupId
                           | ImGuiPopupFlags_AnyPopupLevel);

                for (int i = 0; i < PL_STACK_MAX_SLOTS; ++i)
                {
                    const int col = compactCard ? (i / rows) : 0;
                    const int row = compactCard ? (i % rows) : i;
                    const float x = rowPos.x
                        + static_cast<float>(col) * (rowW + colGap);
                    const float y = rowPos.y
                        + static_cast<float>(row) * (rowH + rowGap);
                    const int pid = PL_PARAM_STACK_SLOT_1 + i;
                    const int curVal = clampi(offsets[i], PL_STACK_SLOT_OFF,
                                              PL_STACK_SLOT_MAX_ST);
                    const bool active = (curVal > PL_STACK_SLOT_OFF);
                    if (active)
                        stackLastActiveOffset_[i] = curVal;
                    const int shownVal = active ? curVal
                                                : stackLastActiveOffset_[i];
                    char tag[8];
                    char valueText[16];
                    std::snprintf(tag, sizeof(tag), "V%d", i + 1);
                    if (active)
                        stackSlotLabel(curVal, valueText, sizeof(valueText));
                    else
                        std::snprintf(valueText, sizeof(valueText), "Off");

                    ImGui::PushID(pid);

                    /* --- V1..V8 On/Off-Toggle --------------------------- */
                    ImGui::SetCursorScreenPos(ImVec2(x, y));
                    ImGui::InvisibleButton("##tg", ImVec2(toggleW, rowH));
                    const bool tgHovered = ImGui::IsItemHovered();
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
                    {
                        beginParamEdit(pid);
                        setParamValue(pid, static_cast<float>(active
                            ? PL_STACK_SLOT_OFF : stackLastActiveOffset_[i]));
                        endParamEdit(pid);
                    }
                    {
                        const ImU32 tgBg = active ? ac(t.emerald, 0.20f)
                                                  : t.bgInput;
                        const ImU32 tgBorder = active ? t.emerald
                            : (tgHovered ? t.borderStrong : t.border);
                        panel(dl, ImVec2(x, y),
                              ImVec2(x + toggleW, y + rowH),
                              (tgHovered && !active) ? t.bgHover : tgBg,
                              tgBorder, 2.0f, 1.0f);
                        const float tagFs = 9.5f;
                        const float tagFss = tagFs * 1.28f;
                        const float tagTw = textWidth(tag, tagFs);
                        text(dl, ImVec2(x + (toggleW - tagTw) * 0.5f,
                                        y + (rowH - tagFss) * 0.5f - 0.5f),
                             active ? t.emerald : t.textMuted, tag, tagFs);
                    }

                    /* --- bipolar Integer-Slider (-24..+24 st, 1-st-Raster) */
                    const ImVec2 slMin(x + toggleW + inGap, y);
                    const ImVec2 slMax(x + rowW - valueW - inGap, y + rowH);
                    const float slW = std::max(12.0f, slMax.x - slMin.x);
                    ImGui::SetCursorScreenPos(slMin);
                    ImGui::InvisibleButton("##sl", ImVec2(slW, rowH));
                    const bool slHovered = ImGui::IsItemHovered();
                    const bool slClicked =
                        ImGui::IsItemClicked(ImGuiMouseButton_Left);
                    const bool slActive = ImGui::IsItemActive();
                    const bool slDouble = slHovered
                        && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                    if (ImGui::IsItemActivated())
                        beginParamEdit(pid);
                    if (ImGui::IsItemDeactivated())
                        endParamEdit(pid);

                    if (slDouble)
                    {
                        beginParamEdit(pid);
                        setParamValue(pid, 0.0f);
                        endParamEdit(pid);
                        /* Der noch gehaltene Klick darf den Wert nicht sofort
                         * wieder auf die Cursorposition ziehen. */
                        sliderResetSuppressParam_ = pid;
                    }
                    else if ((slActive || slClicked)
                             && sliderResetSuppressParam_ != pid)
                    {
                        const float t01 = clampf(
                            (io.MousePos.x - slMin.x) / slW, 0.0f, 1.0f);
                        const int nv = clampi(
                            static_cast<int>(std::lround(
                                -24.0 + static_cast<double>(t01) * 48.0)),
                            PL_STACK_SLOT_MIN_ST, PL_STACK_SLOT_MAX_ST);
                        if (nv != curVal)
                            setParamValue(pid, static_cast<float>(nv));
                    }

                    /* Track, Mittelmarke bei 0 st und bipolarer Fuellstand. */
                    {
                        const float cy = y + rowH * 0.5f;
                        const float trackTop = cy - 3.0f;
                        const float trackBot = cy + 3.0f;
                        const float cx = (slMin.x + slMax.x) * 0.5f;
                        const float tx = slMin.x
                            + (slMax.x - slMin.x)
                              * ((static_cast<float>(shownVal)
                                  - static_cast<float>(PL_STACK_SLOT_MIN_ST))
                                 / 48.0f);
                        panel(dl, ImVec2(slMin.x, trackTop),
                              ImVec2(slMax.x, trackBot), t.bgInput, t.border,
                              2.0f, 1.0f);
                        if (active)
                            dl->AddRectFilled(
                                ImVec2(std::min(cx, tx), trackTop),
                                ImVec2(std::max(cx, tx), trackBot),
                                ac(t.emerald, 0.62f), 1.5f);
                        else
                            dl->AddRectFilled(
                                ImVec2(std::min(cx, tx), trackTop),
                                ImVec2(std::max(cx, tx), trackBot),
                                ac(t.textMuted, 0.28f), 1.5f);
                        dl->AddLine(ImVec2(cx, trackTop - 1.0f),
                                    ImVec2(cx, trackBot + 1.0f),
                                    ac(t.borderStrong, 0.95f), 1.0f);
                        dl->AddCircleFilled(ImVec2(tx, cy),
                                            active ? 4.0f : 3.2f,
                                            active ? t.emerald
                                                   : ac(t.textMuted, 0.75f),
                                            16);
                    }

                    /* --- Wertbox ---------------------------------------- */
                    {
                        const float boxFs = 9.5f;
                        const float boxFss = boxFs * 1.28f;
                        text(dl, ImVec2(x + rowW - valueW + 2.0f,
                                        y + (rowH - boxFss) * 0.5f - 0.5f),
                             active ? t.text : t.textMuted,
                             valueText, boxFs, monoFont());
                    }

                    /* --- Mausrad: +/-1 st auf der gehoverten Zeile ------ */
                    if (!anyPopup && !ImGui::IsAnyItemActive()
                        && io.MouseWheel != 0.0f
                        && ImGui::IsMouseHoveringRect(
                               ImVec2(x, y), ImVec2(x + rowW, y + rowH)))
                    {
                        const int delta = (io.MouseWheel > 0.0f) ? 1 : -1;
                        int next = curVal;
                        bool apply = false;
                        if (active)
                        {
                            next = clampi(curVal + delta,
                                          PL_STACK_SLOT_MIN_ST,
                                          PL_STACK_SLOT_MAX_ST);
                            apply = (next != curVal);
                        }
                        else if (delta > 0)
                        {
                            /* Hochscrollen aktiviert den zuletzt benutzten
                             * Offset; runter laesst Off bewusst Off. */
                            next = clampi(stackLastActiveOffset_[i],
                                          PL_STACK_SLOT_MIN_ST,
                                          PL_STACK_SLOT_MAX_ST);
                            apply = true;
                        }
                        if (apply)
                        {
                            beginParamEdit(pid);
                            setParamValue(pid, static_cast<float>(next));
                            endParamEdit(pid);
                        }
                    }

                    ImGui::PopID();
                }

                const int totalRows = compactCard ? 4 : PL_STACK_MAX_SLOTS;
                const float usedH = static_cast<float>(totalRows)
                                  * (rowH + rowGap) - rowGap;
                /* Hinweistext direkt in die Draw-Liste schreiben (kein
                 * ImGui-Item): so entsteht garantiert kein Scrollbalken,
                 * auch wenn die Karte exakt aufgeht. */
                {
                    const float textY = rowPos.y + usedH + 4.0f;
                    const float textFs = 9.5f;
                    const float lineH = textFs * 1.28f + 1.0f;
                    text(dl, ImVec2(rowPos.x, textY), t.textMuted,
                         "Off = silent. Repeated offsets double a voice "
                         "(e.g. two 0 st).", textFs);
                    if (compactCard)
                    {
                        text(dl, ImVec2(rowPos.x, textY + lineH), t.textMuted,
                             "Mouse wheel steps 1 st.", textFs);
                        text(dl, ImVec2(rowPos.x, textY + 2.0f * lineH),
                             t.textMuted,
                             "Master Pitch and Pitch-Bend transpose the stack.",
                             textFs);
                    }
                    else
                    {
                        text(dl, ImVec2(rowPos.x, textY + lineH), t.textMuted,
                             "Mouse wheel steps 1 st. Master Pitch and "
                             "Pitch-Bend transpose the stack.", textFs);
                    }
                }
            }
            endCard();
            return;
        }

        if (chordMode)
        {
            PL_ChordInfo ci {};
            char sym[32] = {};
            char tones[96] = {};
            ci.valid = haveUi_ && ui_.harmonyMask != 0
                       && ui_.chordRootPc >= 0 && ui_.chordRootPc <= 11;
            ci.held = haveUi_ ? ui_.chordHeld : 0;
            ci.rootPc = haveUi_ ? ui_.chordRootPc : -1;
            ci.bassPc = haveUi_ ? ui_.chordBassPc : -1;
            ci.quality = haveUi_ ? static_cast<PL_ChordQuality>(ui_.chordQuality)
                                 : PL_CHORD_NONE;
            ci.pcMask = haveUi_ ? ui_.harmonyMask : 0;
            pl_chord_format_name(&ci, sym, sizeof(sym));
            pl_chord_format_notes(ci.pcMask, ci.rootPc, tones, sizeof(tones));

            const char* badgeText = "WAITING";
            ImU32 badgeCol = ac(t.textMuted, 0.9f);
            if (ci.valid)
            {
                badgeText = ci.held ? "HELD" : "ACTIVE";
                badgeCol = ci.held ? t.amber : t.emerald;
            }

            if (beginCard("##hmA", pos, ImVec2(w1, size.y),
                          "MIDI CHORD DETECTION", t.emerald, badgeText,
                          badgeCol))
            {
                const float cw = cardContentWidth();
                if (compactCard)
                {
                    /* 760x640: Schalter und Akkordpanel teilen sich die Hoehe,
                     * damit die Karte ohne Scrollbalken auskommt. */
                    ImGui::PushID(PL_PARAM_HARMONY_CHORD_HOLD);
                    const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                    drawParamLabel(PL_PARAM_HARMONY_CHORD_HOLD, rowPos, 84.0f);
                    static const char* const holdItems[2] = { "Off", "On" };
                    int holdCur = (values[PL_PARAM_HARMONY_CHORD_HOLD] > 0.5f)
                                      ? 1 : 0;
                    if (segmented("##b", ImVec2(rowPos.x + 88.0f, rowPos.y),
                                  ImVec2(std::max(60.0f, cw - 88.0f), 22.0f),
                                  holdItems, 2, &holdCur, t.emerald, true))
                        setParamValue(PL_PARAM_HARMONY_CHORD_HOLD,
                                      holdCur ? 1.0f : 0.0f);
                    ImGui::SetCursorScreenPos(
                        ImVec2(rowPos.x, rowPos.y + 24.0f));
                    ImGui::PopID();
                }
                else
                {
                    drawParamControl(PL_PARAM_HARMONY_CHORD_HOLD, t.emerald, cw);
                    ImGui::Spacing();
                }

                /* Live-Akkordsymbol + Akkordtoene. */
                {
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    const ImVec2 rp = ImGui::GetCursorScreenPos();
                    const float rW = std::max(120.0f,
                                              ImGui::GetContentRegionAvail().x);
                    const float rH = compactCard ? 26.0f : 46.0f;
                    ImGui::Dummy(ImVec2(rW, rH));
                    panel(dl, rp, ImVec2(rp.x + rW, rp.y + rH),
                          t.bgInput, t.border, 3.0f, 1.0f);
                    const char* shown = (sym[0] != '\0') ? sym
                                                         : "Play MIDI chord...";
                    text(dl, ImVec2(rp.x + 10.0f,
                                    rp.y + (compactCard ? 5.0f : 10.0f)),
                         ci.valid ? t.emerald : t.textMuted, shown,
                         compactCard ? 15.0f : 20.0f, monoFont());
                    if (ci.valid && tones[0] != '\0')
                        text(dl, ImVec2(rp.x + rW * 0.58f,
                                        rp.y + (compactCard ? 9.0f : 16.0f)),
                             t.textSecond, tones,
                             compactCard ? 8.0f : 10.0f, monoFont());
                }

                /* 12-Noten-Streifen: Akkordtoene, Grundton-Rahmen, Slash-Bass. */
                {
                    static const char* const noteNames[12] = {
                        "C", "C#", "D", "Eb", "E", "F",
                        "F#", "G", "Ab", "A", "Bb", "B"
                    };
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    const ImVec2 stripPos = ImGui::GetCursorScreenPos();
                    const float stripW = std::max(120.0f,
                                                  ImGui::GetContentRegionAvail().x);
                    const float cellH = compactCard ? 16.0f : 24.0f;
                    const float cellW = stripW / 12.0f;
                    const int rootPc = ci.valid ? ci.rootPc : -1;
                    const int bassPc = ci.valid ? ci.bassPc : -1;
                    ImGui::Dummy(ImVec2(stripW, cellH));
                    for (int i = 0; i < 12; ++i)
                    {
                        const bool tone = ci.valid
                            && (ci.pcMask & (uint16_t)(1u << i)) != 0;
                        const bool isRoot = (i == rootPc);
                        const bool isBass = (bassPc >= 0 && i == bassPc
                                             && bassPc != rootPc);
                        const ImVec2 cmin(
                            stripPos.x + static_cast<float>(i) * cellW,
                            stripPos.y);
                        const ImVec2 cmax(cmin.x + cellW - 2.0f, cmin.y + cellH);
                        dl->AddRectFilled(cmin, cmax,
                            tone ? ac(t.emerald, 0.26f) : t.bgInput, 2.0f);
                        dl->AddRect(cmin, cmax,
                            isRoot ? t.emerald : t.border, 2.0f, 0,
                            isRoot ? 1.8f : 1.0f);
                        if (isBass)
                            dl->AddRectFilled(
                                ImVec2(cmin.x + 3.0f, cmax.y - 3.0f),
                                ImVec2(cmax.x - 3.0f, cmax.y - 1.0f), t.cyan);
                        const float tw = textWidth(noteNames[i],
                                                   compactCard ? 7.5f : 9.0f,
                                                   monoFont());
                        text(dl, ImVec2(cmin.x + (cellW - tw) * 0.5f,
                                        cmin.y + (compactCard ? 2.0f : 4.0f)),
                             tone ? t.emerald : t.textMuted, noteNames[i],
                             compactCard ? 7.5f : 9.0f, monoFont());
                    }
                }
                if (!compactCard)
                {
                    ImGui::Spacing();
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
                    ImGui::TextColored(toVec4(ci.valid ? t.emerald
                                                       : t.textMuted),
                        ci.valid
                            ? (ci.held ? "Held: the last chord stays until the "
                                         "next one starts. Play MIDI to change it."
                                       : "Active: harmony voices follow the "
                                         "played chord around your melody.")
                            : "Play a MIDI chord. The detector waits 20 ms for "
                              "staggered notes, then commits cleanly.");
                    ImGui::PopTextWrapPos();
                }
            }
            endCard();
        }
        else if (beginCard("##hmA", pos, ImVec2(w1, size.y), "Key & Scale",
                      t.emerald, scaleMode ? "Active" : "Pitch Mode: Scale",
                      scaleMode ? t.emerald : ac(t.textMuted, 0.75f)))
        {
            const float cw = cardContentWidth();
            drawLabeledCombo("Key", PL_PARAM_HARMONY_KEY, t.emerald, cw);
            drawLabeledCombo("Scale", PL_PARAM_HARMONY_SCALE, t.emerald, cw);

            ImGui::Spacing();
            ImGui::TextColored(toVec4(t.textMuted), "SCALE NOTES");
            {
                static const char* const noteNames[12] = {
                    "C", "C#", "D", "Eb", "E", "F",
                    "F#", "G", "Ab", "A", "Bb", "B"
                };
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 stripPos = ImGui::GetCursorScreenPos();
                const float stripW = std::max(120.0f,
                                              ImGui::GetContentRegionAvail().x);
                const float cellH = 28.0f;
                const float cellW = stripW / 12.0f;
                ImGui::Dummy(ImVec2(stripW, cellH));
                for (int i = 0; i < 12; ++i)
                {
                    const bool scaleTone = (mask & (uint16_t)(1u << i)) != 0;
                    const bool isRoot = (i == ((keyNow % 12) + 12) % 12);
                    const ImVec2 cmin(stripPos.x + static_cast<float>(i) * cellW,
                                      stripPos.y);
                    const ImVec2 cmax(cmin.x + cellW - 2.0f, cmin.y + cellH);
                    dl->AddRectFilled(cmin, cmax,
                        scaleTone ? ac(t.emerald, 0.26f) : t.bgInput, 2.0f);
                    dl->AddRect(cmin, cmax,
                        isRoot ? t.emerald : t.border, 2.0f, 0,
                        isRoot ? 1.6f : 1.0f);
                    const float tw = textWidth(noteNames[i], 9.0f, monoFont());
                    text(dl, ImVec2(cmin.x + (cellW - tw) * 0.5f, cmin.y + 6.0f),
                         scaleTone ? t.emerald : t.textMuted, noteNames[i],
                         9.0f, monoFont());
                }
            }
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
            ImGui::TextColored(toVec4(scaleMode ? t.emerald : t.textMuted),
                scaleMode ? "Active: harmonies follow the detected voice."
                       : "Select Pitch Mode: Scale to activate the harmony "
                         "voices. Key and scale stay editable for presets.");
            ImGui::PopTextWrapPos();
        }
        if (!chordMode)
            endCard();

        if (beginCard("##hmB", p2, ImVec2(w2, size.y), "Voicing & Feel",
                      t.emerald, nullptr, t.emerald))
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float cw = cardContentWidth();
            const int voicingNow = static_cast<int>(
                values[PL_PARAM_HARMONY_VOICING] + 0.5f);
            drawLabeledCombo("Voicing", PL_PARAM_HARMONY_VOICING,
                             t.emerald, cw);

            /* Row 2: custom slot selector or a compact live role strip. */
            {
                static const int kSlotParams[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
                    PL_PARAM_HARMONY_SLOT_1, PL_PARAM_HARMONY_SLOT_2,
                    PL_PARAM_HARMONY_SLOT_3, PL_PARAM_HARMONY_SLOT_4,
                    PL_PARAM_HARMONY_SLOT_5, PL_PARAM_HARMONY_SLOT_6,
                    PL_PARAM_HARMONY_SLOT_7, PL_PARAM_HARMONY_SLOT_8
                };
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                if (voicingNow == PL_HVOICE_CUSTOM_CHOIR)
                {
                    /* WP-81d: superkompaktes 2x4-Grid, damit alle acht
                     * Custom-Slots plus Snap/Pull/Avoid ohne Scrollbalken
                     * in die Karte passen. */
                    const float helpW = 16.0f;
                    const float slotGap = 4.0f;
                    const float rowGap = 2.0f;
                    const float slotH = 22.0f;
                    const float groupW = (cw - helpW - 3.0f * slotGap) / 4.0f;
                    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                        ImVec2(6.0f, 2.5f));
                    for (int i = 0; i < PL_HARMONY_MAX_CUSTOM_SLOTS; ++i)
                    {
                        const int line = i / 4;
                        const int col = i % 4;
                        const float x = rowPos.x
                            + static_cast<float>(col) * (groupW + slotGap);
                        const float y = rowPos.y
                            + static_cast<float>(line) * (slotH + rowGap);
                        char tag[8];
                        std::snprintf(tag, sizeof(tag), "V%d", i + 1);
                        text(dl, ImVec2(x, y + 3.0f), t.textSecond,
                             tag, 9.0f);
                        const PL_ParamDesc* d = pl_params_at(kSlotParams[i]);
                        ImGui::PushID(kSlotParams[i]);
                        ImGui::SetCursorScreenPos(ImVec2(x + 16.0f, y));
                        ImGui::SetNextItemWidth(groupW - 16.0f);
                        int cur = static_cast<int>(values[kSlotParams[i]] + 0.5f);
                        if (cur < 0) cur = 0;
                        if (d != nullptr && cur >= d->nChoices)
                            cur = d->nChoices - 1;
                        if (d != nullptr && d->choices != nullptr
                            && ImGui::Combo("##slot", &cur, d->choices,
                                            d->nChoices))
                            setParamValue(kSlotParams[i],
                                          static_cast<float>(cur));
                        ImGui::PopID();
                    }
                    ImGui::PopStyleVar();
                    helpDotRich("##slotHelp",
                        ImVec2(rowPos.x + cw - helpW + 2.0f, rowPos.y + 2.0f),
                        "Vocal ranges",
                        "Each slot owns a fixed vocal register.",
                        "Bass G1-D3 · Baritone E2-A3 · Tenor A2-F4 · "
                        "Alto F3-D5 · Soprano C4-F6. Follow slots move a third "
                        "or fifth around the melody; Off leaves a slot silent.",
                        "Custom Choir", t.cyan);
                    ImGui::SetCursorScreenPos(
                        ImVec2(rowPos.x,
                               rowPos.y + 2.0f * slotH + rowGap));
                }
                else
                {
                    char line[320];
                    size_t used = 0;
                    line[0] = '\0';
                    for (int v = 0; v < PL_MAX_VOICES; ++v)
                    {
                        const int role = haveUi_ ? ui_.harmonyRole[v]
                                                 : PL_HROLE_NONE;
                        if (role == PL_HROLE_NONE)
                            continue;
                        const int note = haveUi_ ? ui_.voiceNote[v] : -1;
                        char nm[8] = "--";
                        if (note >= 0 && note <= 127)
                            noteName(note, nm, sizeof(nm));
                        const char* roleShort = pl_harmony_role_short(
                                                    static_cast<uint8_t>(role));
                        const char* sep = (used > 0) ? " · " : "";
                        std::snprintf(line + used, sizeof(line) - used,
                                      "%s%s (%s)", sep, roleShort, nm);
                        used = std::strlen(line);
                        if (used + 24 >= sizeof(line))
                            break;
                    }
                    if (line[0] == '\0')
                        std::snprintf(line, sizeof(line),
                                      "No harmony voices yet - sing a note.");
                    /* WP-81d: der Grosschor braucht acht Stimmen; sonst sieht
                     * man sofort, warum nur ein Teil klingt. */
                    {
                        const int maxVNow = static_cast<int>(
                            values[PL_PARAM_MAX_VOICES] + 0.5f);
                        if (voicingNow == PL_HVOICE_BIG_CHOIR_8V
                            && maxVNow < 8)
                        {
                            const size_t usedNow = std::strlen(line);
                            std::snprintf(line + usedNow,
                                          sizeof(line) - usedNow,
                                          "  (%d/8 active - raise Max Voices "
                                          "in Voices & Mix)", maxVNow);
                        }
                    }
                    ImGui::Dummy(ImVec2(cw, kControlH));
                    float fs = 9.5f;
                    if (textWidth(line, fs) > cw)
                        fs = 8.0f;
                    text(dl, ImVec2(rowPos.x, rowPos.y + 7.0f),
                         harmonyActive ? t.emerald : t.textSecond, line, fs);
                    ImGui::SetCursorScreenPos(
                        ImVec2(rowPos.x, rowPos.y + kRowPitch));
                }
            }

            drawLabeledSlider("Pitch Snap", PL_PARAM_HARMONY_TRACK,
                              t.emerald, cw, "%.0f %%");
            drawLabeledSlider("Pitch Pull", PL_PARAM_HARMONY_PULL_SEC,
                              t.emerald, cw, "%.2f s");
            drawLabeledSlider("Choir Motion", PL_PARAM_HARMONY_MOTION,
                              t.emerald, cw, "%.0f %%");
            drawParamControl(PL_PARAM_HARMONY_AVOID_LEAD, t.emerald, cw);
        }
        endCard();
        return;
    }

    if (deckTab_ == DeckHumanize)
    {
        const bool compactCard = (size.y < 190.0f);
        static const float kPresets[4][7] = {
            {  0.0f, 12.0f, 10.0f, 35.0f, 30.0f,  0.0f,  0.0f }, /* Off          */
            { 40.0f,  8.0f,  6.0f, 20.0f, 20.0f,  2.0f, 50.0f }, /* Tight Studio */
            { 65.0f, 15.0f, 11.0f, 40.0f, 35.0f,  3.5f, 50.0f }, /* Warm Choir   */
            { 90.0f, 24.0f, 18.0f, 65.0f, 55.0f,  5.5f, 40.0f }  /* Gospel Loose */
        };
        static const char* const kPresetNames[4] = {
            "Off", "Tight Studio", "Warm Choir", "Gospel Loose"
        };

        if (beginCard("##humA", pos, ImVec2(w1, size.y),
                      "HUMANIZE & LIVE VOICES", t.amber, "ORGANIC", t.amber))
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float cw = cardContentWidth();
            drawParamControl(PL_PARAM_HUMANIZE_AMOUNT, t.amber, cw);

            /* Vier Studio-Presets: reine UI-Kurzwege, keine Host-Parameter. */
            {
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                const float pad = 4.0f;
                const float bw = (cw - 3.0f * pad) / 4.0f;
                ImGui::PushID("humPresets");
                for (int i = 0; i < 4; ++i)
                {
                    ImGui::PushID(i);
                    const ImVec2 bp(rowPos.x + static_cast<float>(i) * (bw + pad),
                                    rowPos.y);
                    if (segButton(dl, "##p", bp, ImVec2(bw, 22.0f),
                                  kPresetNames[i], false, t.amber))
                    {
                        setParamValue(PL_PARAM_HUMANIZE_AMOUNT, kPresets[i][0]);
                        setParamValue(PL_PARAM_HUMANIZE_TIMING_MS, kPresets[i][1]);
                        setParamValue(PL_PARAM_HUMANIZE_DETUNE_CENTS, kPresets[i][2]);
                        setParamValue(PL_PARAM_HUMANIZE_SCOOP, kPresets[i][3]);
                        setParamValue(PL_PARAM_HUMANIZE_DYNAMICS, kPresets[i][4]);
                        setParamValue(PL_PARAM_HUMANIZE_FORMANT_SPREAD,
                                      kPresets[i][5]);
                        setParamValue(PL_PARAM_HUMANIZE_RETRIGGER_MS,
                                      kPresets[i][6]);
                    }
                    ImGui::PopID();
                }
                ImGui::PopID();
                ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 26.0f));
            }

            /* WP-99d: 16-Voice-Swarm-Canvas statt 8 Textkasten.
             * X = Timing Spread, Y = Drift + Onset-Scoop, Punktgroesse =
             * Voice Dynamics, Farbe = Formant Spread. Ein 10-Frame-Schweif
             * macht den Aufwaertsbogen des Scoops sichtbar. */
            {
                const bool on = values[PL_PARAM_HUMANIZE_AMOUNT] > 0.5f;
                const float availH = ImGui::GetContentRegionAvail().y;
                const float canvasH = std::max(compactCard ? 54.0f : 92.0f,
                                               availH - 2.0f);
                const ImVec2 cmin = ImGui::GetCursorScreenPos();
                const ImVec2 cmax(cmin.x + cw, cmin.y + canvasH);
                ImGui::Dummy(ImVec2(cw, canvasH));

                dl->AddRectFilled(cmin, cmax, t.bgInput, 3.0f);
                dl->AddRect(cmin, cmax, on ? ac(t.borderStrong, 0.9f)
                                           : t.border, 3.0f, 0, 1.0f);

                const float padL = 14.0f;
                const float padR = 10.0f;
                /* WP-99e: etwas mehr Innenabstand oben/unten, damit die
                 * groesseren Legenden-Labels nicht in die Punktwolke ragen. */
                const float padT = compactCard ? 13.0f : 16.0f;
                const float padB = compactCard ? 15.0f : 18.0f;
                const float x0 = cmin.x + padL;
                const float xMax = std::max(x0 + 20.0f, cmax.x - padR);
                const float yTop = cmin.y + padT;
                const float yBot = std::max(yTop + 18.0f, cmax.y - padB);
                const float yMid = 0.5f * (yTop + yBot);
                const float halfH = 0.5f * (yBot - yTop);

                /* Dezente Zeitraster (10/20/30 ms) und +-100-ct-Linien. */
                for (int gi = 1; gi <= 2; ++gi)
                {
                    const float gx = x0 + (xMax - x0)
                                     * static_cast<float>(gi) / 3.0f;
                    dl->AddLine(ImVec2(gx, yTop), ImVec2(gx, yBot),
                                ac(t.border, 0.45f), 1.0f);
                }
                const float g100 = halfH * (100.0f / 145.0f);
                dl->AddLine(ImVec2(x0, yMid - g100), ImVec2(xMax, yMid - g100),
                            ac(t.border, 0.35f), 1.0f);
                dl->AddLine(ImVec2(x0, yMid + g100), ImVec2(xMax, yMid + g100),
                            ac(t.border, 0.35f), 1.0f);

                /* 0-ct-Mitte und 0-ms-Onset-Linie. */
                dl->AddLine(ImVec2(x0, yMid), ImVec2(xMax, yMid),
                            ac(t.borderStrong, 0.95f), 1.0f);
                dl->AddLine(ImVec2(x0, yTop), ImVec2(x0, yBot),
                            t.borderStrong, 1.0f);

                int activeCount = 0;
                for (int v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
                {
                    const int state = haveUi_ ? ui_.voiceState[v]
                                              : PL_VOICE_IDLE;
                    if (state != PL_VOICE_IDLE)
                        ++activeCount;
                }

                /* Mikro-Legende: keine Zahlen, nur die vier Dimensionen.
                 * WP-99e: groessere Schrift (9,5 px, kompakt 8,5 px), damit
                 * die Achsen-Labels auf 1140x800 UND 760x640 lesbar sind. */
                {
                    const float fs = compactCard ? 8.5f : 9.5f;
                    const float fsPill = compactCard ? 9.0f : 10.0f;
                    const float ly = cmin.y + (compactCard ? 6.5f : 7.5f);

                    text(dl, ImVec2(x0 + 3.0f, cmin.y + 3.0f), t.textMuted,
                         "SWARM", fs, monoFont());
                    {
                        const float lx = x0 + (compactCard ? 46.0f : 52.0f);
                        dl->AddCircleFilled(ImVec2(lx, ly), 2.8f, t.cyan);
                        text(dl, ImVec2(lx + 6.0f, cmin.y + 2.5f),
                             t.textMuted, "-Fmt", fs, monoFont());
                        dl->AddCircleFilled(
                            ImVec2(lx + (compactCard ? 36.0f : 42.0f), ly),
                            2.8f, t.violet);
                        text(dl,
                             ImVec2(lx + (compactCard ? 36.0f : 42.0f) + 6.0f,
                                    cmin.y + 2.5f),
                             t.textMuted, "+Fmt", fs, monoFont());
                    }
                    if (activeCount > 0)
                    {
                        char pill[16];
                        std::snprintf(pill, sizeof(pill), "%dv", activeCount);
                        textRight(dl, ImVec2(xMax - 2.0f, cmin.y + 3.0f),
                                  on ? t.emerald : t.textMuted, pill, fsPill,
                                  monoFont());
                    }
                    text(dl,
                         ImVec2(cmin.x + 4.0f,
                                cmax.y - (compactCard ? 12.5f : 14.0f)),
                         t.textMuted, "0 ms", fs, monoFont());
                    textRight(dl,
                              ImVec2(cmax.x - 4.0f,
                                     cmax.y - (compactCard ? 12.5f : 14.0f)),
                              t.textMuted, "Delay \xe2\x86\x92", fs,
                              monoFont());
                }

                for (int v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
                {
                    const bool vActive = on && haveUi_
                        && ui_.voiceState[v] != PL_VOICE_IDLE;
                    if (!vActive)
                    {
                        swarmTrailCount_[v] = 0;
                        if (on)
                        {
                            /* Ruhende Stimme: nur ein blasser Tick an 0 ms. */
                            dl->AddCircleFilled(ImVec2(x0, yMid), 1.0f,
                                                ac(t.textMuted, 0.25f));
                        }
                        continue;
                    }

                    const float delayMs = ui_.voiceHumDelayMs[v];
                    const float cents = ui_.voiceHumCents[v];
                    const float fmtPct = ui_.voiceHumFormantPct[v];
                    const float gain = ui_.voiceHumGain[v];

                    float px = x0 + clampf(delayMs / 30.0f, 0.0f, 1.0f)
                                    * (xMax - x0);
                    if (delayMs < 0.05f)
                        px += (static_cast<float>(v % 3) - 1.0f) * 1.2f;
                    px = clampf(px, x0, xMax);

                    const float ny = cents / (std::fabs(cents) + 45.0f);
                    const float py = clampf(yMid - ny * halfH, yTop, yBot);

                    float r = clampf(4.2f + (gain - 1.0f) * 11.0f, 2.4f, 6.8f);
                    if (compactCard)
                        r *= 0.85f;

                    const float nf = clampf(fmtPct / 15.0f, -1.0f, 1.0f);
                    const ImU32 col = (nf < 0.0f)
                        ? mix(t.amber, t.cyan, -nf)
                        : mix(t.amber, t.violet, nf);

                    /* Bewegungs-Schweif: einmal pro Frame fortschreiben. */
                    int& head = swarmTrailHead_[v];
                    int& count = swarmTrailCount_[v];
                    swarmTrailX_[v][head] = px;
                    swarmTrailY_[v][head] = py;
                    head = (head + 1) % kSwarmTrailLen;
                    if (count < kSwarmTrailLen)
                        ++count;

                    for (int k = 1; k < count; ++k)
                    {
                        const int i0 = (head - count + k - 1
                                        + kSwarmTrailLen) % kSwarmTrailLen;
                        const int i1 = (i0 + 1) % kSwarmTrailLen;
                        const float u = static_cast<float>(k)
                                      / static_cast<float>(kSwarmTrailLen);
                        dl->AddLine(
                            ImVec2(swarmTrailX_[v][i0], swarmTrailY_[v][i0]),
                            ImVec2(swarmTrailX_[v][i1], swarmTrailY_[v][i1]),
                            ac(col, 0.05f + 0.50f * u), 1.0f + u);
                    }

                    dl->AddCircleFilled(ImVec2(px, py), r + 2.5f,
                                        ac(col, 0.20f));
                    dl->AddCircleFilled(ImVec2(px, py), r, ac(col, 0.95f));
                }

                if (ImGui::IsMouseHoveringRect(cmin, cmax))
                {
                    ImGui::SetTooltip(
                        "Voice Swarm\n"
                        "X = Timing Spread (0..30 ms)\n"
                        "Y + trail = Pitch Drift & Onset Scoop\n"
                        "Size = Voice Dynamics\n"
                        "Color = Formant Spread (cyan - / magenta +)");
                }
            }
        }
        endCard();

        if (beginCard("##humB", p2, ImVec2(w2, size.y),
                      "VOCAL CHARACTER", t.amber, nullptr, t.amber))
        {
            const float cw = cardContentWidth();
            /* WP-99c: sechs Slider muessen auch im kompakten 760x640-Deck
             * ohne Clipping und ohne Scrollbar passen -> etwas engerer
             * Zeilenabstand. Nur bei wirklich kurzem Deck (760x640), nicht
             * beim normalen 1140x800-Deck. */
            rowPitchOverride_ = (size.y < 240.0f) ? 22.0f : 25.0f;
            drawLabeledSlider("Timing Spread", PL_PARAM_HUMANIZE_TIMING_MS,
                              t.amber, cw, "%.1f ms");
            drawLabeledSlider("Pitch Drift", PL_PARAM_HUMANIZE_DETUNE_CENTS,
                              t.amber, cw, "%.1f ct");
            drawLabeledSlider("Onset Scoop", PL_PARAM_HUMANIZE_SCOOP,
                              t.amber, cw, "%.0f %%");
            drawLabeledSlider("Voice Dynamics", PL_PARAM_HUMANIZE_DYNAMICS,
                              t.amber, cw, "%.0f %%");
            drawLabeledSlider("Formant Spread",
                              PL_PARAM_HUMANIZE_FORMANT_SPREAD,
                              t.amber, cw, "%.1f %%");
            drawLabeledSlider("Attack Retrigger",
                              PL_PARAM_HUMANIZE_RETRIGGER_MS,
                              t.amber, cw, "%.0f ms");
            rowPitchOverride_ = 0.0f;
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cw);
            {
                const bool formantOn =
                    values[PL_PARAM_HUMANIZE_AMOUNT] > 0.5f
                    && values[PL_PARAM_HUMANIZE_FORMANT_SPREAD] > 0.05f;
                const int fMode =
                    static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
                if (formantOn && fMode != 1)
                    ImGui::TextColored(toVec4(t.amber),
                        "Formant Spread requires Formant Mode: Preserve");
                else
                    ImGui::TextColored(toVec4(t.textMuted),
                        "0 ms latency \xc2\xb7 1/f drift, scoop & formant spread");
            }
            ImGui::PopTextWrapPos();
        }
        endCard();
        return;
    }

    if (deckTab_ == DeckVoices)
    {
        if (beginCard("##vmA", pos, ImVec2(w1, size.y), "Pitch Control & Glide",
                      t.emerald, nullptr, t.emerald))
        {
            const float cw = cardContentWidth();
            drawParamControl(PL_PARAM_PITCH_SOURCE, t.emerald, cw);

            /* MIDI Tracking as a segmented bar. Short cell labels keep the
             * three-way choice readable when the card gets narrow. */
            const float refCtrlW = std::max(60.0f,
                cw - clampf(cw * 0.48f, 150.0f, 230.0f) - 8.0f);
            if (refCtrlW < 210.0f)
            {
                static const char* const shortRef[3] =
                    { "Target", "Relative", "Root" };
                drawLabeledSegmented("MIDI Tracking", PL_PARAM_PITCH_REFERENCE,
                                     t.emerald, cw, shortRef, 3);
            }
            else
            {
                drawLabeledSegmented("MIDI Tracking", PL_PARAM_PITCH_REFERENCE,
                                     t.emerald, cw);
            }

            drawLabeledSlider("Root Note", PL_PARAM_FIXED_REFERENCE_NOTE,
                              t.emerald, cw, "%.0f");
            drawLabeledSlider("Pitch Offset", PL_PARAM_PITCH_SEMITONES,
                              t.cyan, cw, "%+.2f st");
            drawLabeledSlider("Glide", PL_PARAM_GLIDE_MS, t.emerald, cw, "%.0f ms");
            /* WP-92/WP-100c: Portamento als stufenloser ms-Slider. */
            drawLabeledSlider("Portamento", PL_PARAM_PORTAMENTO_MODE,
                              t.emerald, cw);
        }
        endCard();

        /* WP-100: Badge zeigt den aktiven Unison-Zustand des Pitch-Modus. */
        const int uniMode =
            static_cast<int>(values[PL_PARAM_VOICE_UNISON] + 0.5f);
        const int uniSrc =
            static_cast<int>(values[PL_PARAM_PITCH_SOURCE] + 0.5f);
        char uniBadge[32];
        const char* uniBadgeText = "Latency-compensated Dry";
        if (uniMode > 0 && uniSrc == PL_SRC_FIXED_STACK)
            uniBadgeText = "Fixed Stack uses Stack Fill";
        else if (uniMode > 0 && uniSrc >= 2 && uniSrc <= 5)
        {
            std::snprintf(uniBadge, sizeof(uniBadge), (uniMode == PL_UNISON_FILL)
                              ? "Voice Fill" : "Unison %dx", uniMode + 1);
            uniBadgeText = uniBadge;
        }

        if (beginCard("##vmB", p2, ImVec2(w2, size.y), "Voice Pool & Stereo Mix",
                      t.emerald, uniBadgeText, t.emerald))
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
        }
        endCard();
        return;
    }

    if (deckTab_ == DeckMidi)
    {
        if (beginCard("##miA", pos, ImVec2(w1, size.y), "MIDI-In Expression",
                      t.cyan, "CC1 · PB · AT · Vel", t.cyan))
        {
            const float cw = cardContentWidth();
            drawLabeledSlider("Pitch Wheel Range", PL_PARAM_PITCH_WHEEL_RANGE,
                              t.cyan, cw, "%.0f st");
            drawLabeledSlider("Velocity Depth", PL_PARAM_VELOCITY_DEPTH,
                              t.cyan, cw, "%.0f %%");
            drawLabeledSlider("Mod Depth", PL_PARAM_MOD_DEPTH_CENTS, t.cyan,
                              cw, "%.0f ct");
            drawParamControl(PL_PARAM_AFTERTOUCH_MODE, t.cyan, cw);
        }
        endCard();

        if (beginCard("##miB", p2, ImVec2(w2, size.y), "MIDI-Out (Audio -> MIDI)",
                      t.emerald, nullptr, t.emerald))
        {
            const float cw = cardContentWidth();
            drawParamControl(PL_PARAM_MIDI_OUT_ENABLED, t.emerald, cw);
            drawLabeledSlider("MIDI Out Bend", PL_PARAM_BEND_RANGE, t.emerald,
                              cw, "%.0f st");
            drawLabeledSlider("Velocity Floor", PL_PARAM_VELOCITY_FLOOR,
                              t.emerald, cw, "%.1f dBFS");
            drawLabeledSlider("Velocity Ceiling", PL_PARAM_VELOCITY_CEILING,
                              t.emerald, cw, "%.1f dBFS");
        }
        endCard();
        return;
    }

    /* Detection (WP-97: Input 1 Main / Input 2 Sidechain sub-tabs). */
    if (beginCard("##detA", pos, ImVec2(w1, size.y),
                  "Pitch Detection", t.cyan,
                  "0 smp audio latency", t.cyan))
    {
        const float cw = cardContentWidth();
        ImDrawList* dl = ImGui::GetWindowDrawList();

        /* 2-segment sub-tab bar across the full card width. */
        {
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            const float pad = 4.0f;
            const float bw = (cw - pad) * 0.5f;
            ImGui::PushID("detSubTabs");
            if (segButton(dl, "##st0", rowPos, ImVec2(bw, 24.0f),
                          "Input 1 (Main)", detSubTab_ == 0, t.cyan))
                detSubTab_ = 0;
            if (segButton(dl, "##st1",
                          ImVec2(rowPos.x + bw + pad, rowPos.y),
                          ImVec2(bw, 24.0f), "Input 2 (Sidechain)",
                          detSubTab_ == 1, t.cyan))
                detSubTab_ = 1;
            ImGui::PopID();
            ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 28.0f));
        }

        /* Four per-input Quick-Presets. They never touch the chosen detector. */
        {
            static const float kDetPresets[4][7] = {
                /* profile, minHz, maxHz, gateDb, conf, yin, smoothing */
                { 0.0f,  60.0f, 1200.0f, -66.0f, 0.70f, 0.15f, 1.00f }, /* Vocal   */
                { 1.0f,  25.0f,  600.0f, -36.0f, 0.70f, 0.15f, 0.60f }, /* Bass    */
                { 0.0f, 350.0f, 4000.0f, -54.0f, 0.70f, 0.15f, 0.80f }, /* Whistle */
                { 0.0f,  25.0f, 1200.0f, -66.0f, 0.70f, 0.15f, 1.00f }  /* Full    */
            };
            static const char* const kDetPresetNames[4] = {
                "Vocal", "Bass", "Whistle", "Full"
            };
            const ImVec2 rowPos = ImGui::GetCursorScreenPos();
            const float pad = 4.0f;
            const float bw = (cw - 3.0f * pad) / 4.0f;
            ImGui::PushID("detPresets");
            for (int i = 0; i < 4; ++i)
            {
                ImGui::PushID(i);
                const ImVec2 bp(rowPos.x + static_cast<float>(i) * (bw + pad),
                                rowPos.y);
                if (segButton(dl, "##p", bp, ImVec2(bw, 22.0f),
                              kDetPresetNames[i], false, t.cyan))
                {
                    if (detSubTab_ == 0)
                    {
                        setParamValue(PL_PARAM_DETECTION_PROFILE, kDetPresets[i][0]);
                        setParamValue(PL_PARAM_PITCH_MIN_HZ, kDetPresets[i][1]);
                        setParamValue(PL_PARAM_PITCH_MAX_HZ, kDetPresets[i][2]);
                        setParamValue(PL_PARAM_LEVEL_GATE_DB, kDetPresets[i][3]);
                        setParamValue(PL_PARAM_CONFIDENCE_GATE, kDetPresets[i][4]);
                        setParamValue(PL_PARAM_PITCH_THRESHOLD, kDetPresets[i][5]);
                        setParamValue(PL_PARAM_TRACKING_RESPONSIVENESS,
                                      kDetPresets[i][6]);
                    }
                    else
                    {
                        /* Input 2: same profile/range/gate values, no Input-1
                         * changes. */
                        setParamValue(PL_PARAM_REF_DETECTION_PROFILE,
                                      kDetPresets[i][0]);
                        setParamValue(PL_PARAM_REF_PITCH_MIN_HZ,
                                      kDetPresets[i][1]);
                        setParamValue(PL_PARAM_REF_PITCH_MAX_HZ,
                                      kDetPresets[i][2]);
                        setParamValue(PL_PARAM_REF_LEVEL_GATE_DB,
                                      kDetPresets[i][3]);
                    }
                }
                ImGui::PopID();
            }
            ImGui::PopID();
            ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 26.0f));
        }

        if (detSubTab_ == 0)
        {
            drawParamControl(PL_PARAM_PITCH_DETECTOR, t.cyan, cw);
            drawParamControl(PL_PARAM_DETECTION_PROFILE, t.cyan, cw);
            drawLabeledSlider("Tuning (A4)", PL_PARAM_A4, t.cyan, cw,
                              "%.1f Hz");
            drawLabeledSlider("Pitch Min", PL_PARAM_PITCH_MIN_HZ, t.cyan, cw,
                              "%.0f Hz");
            drawLabeledSlider("Pitch Max", PL_PARAM_PITCH_MAX_HZ, t.cyan, cw,
                              "%.0f Hz");
        }
        else
        {
            drawParamControl(PL_PARAM_REF_PITCH_DETECTOR, t.cyan, cw);
            drawParamControl(PL_PARAM_REF_DETECTION_PROFILE, t.cyan, cw);
            drawLabeledSlider("Pitch Min", PL_PARAM_REF_PITCH_MIN_HZ, t.cyan,
                              cw, "%.0f Hz");
            drawLabeledSlider("Pitch Max", PL_PARAM_REF_PITCH_MAX_HZ, t.cyan,
                              cw, "%.0f Hz");
            {
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                if (segButton(dl, "##copyMain", rowPos, ImVec2(cw, 22.0f),
                              "Copy from Input 1", false, t.cyan))
                {
                    setParamValue(PL_PARAM_REF_PITCH_DETECTOR,
                                  values[PL_PARAM_PITCH_DETECTOR]);
                    setParamValue(PL_PARAM_REF_DETECTION_PROFILE,
                                  values[PL_PARAM_DETECTION_PROFILE]);
                    setParamValue(PL_PARAM_REF_PITCH_MIN_HZ,
                                  values[PL_PARAM_PITCH_MIN_HZ]);
                    setParamValue(PL_PARAM_REF_PITCH_MAX_HZ,
                                  values[PL_PARAM_PITCH_MAX_HZ]);
                    setParamValue(PL_PARAM_REF_LEVEL_GATE_DB,
                                  values[PL_PARAM_LEVEL_GATE_DB]);
                }
                ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + 26.0f));
            }
        }
    }
    endCard();

    if (beginCard("##detB", p2, ImVec2(w2, size.y), "Gating & Tracking", t.cyan,
                  "12 kHz internal", t.cyan))
    {
        const float cw = cardContentWidth();
        if (detSubTab_ == 0)
            drawLabeledSlider("Level Gate", PL_PARAM_LEVEL_GATE_DB, t.cyan,
                              cw, "%.1f dBFS");
        else
            drawLabeledSlider("Sidechain Level Gate",
                              PL_PARAM_REF_LEVEL_GATE_DB, t.cyan, cw,
                              "%.1f dBFS");

        if (detSubTab_ == 1)
            ImGui::TextColored(toVec4(t.textMuted),
                               "Shared (Main & Sidechain)");

        drawLabeledSlider("Confidence Gate", PL_PARAM_CONFIDENCE_GATE, t.cyan,
                          cw, "%.2f");
        {
            const int det = static_cast<int>(
                (detSubTab_ == 0 ? values[PL_PARAM_PITCH_DETECTOR]
                                 : values[PL_PARAM_REF_PITCH_DETECTOR])
                + 0.5f);
            drawLabeledSlider(det == PL_DETECT_ALGO_MPM ? "MPM Sensitivity"
                                                        : "YIN Threshold",
                              PL_PARAM_PITCH_THRESHOLD, t.cyan, cw, "%.3f");
        }
        drawLabeledSlider("Tracking Smoothing", PL_PARAM_TRACKING_RESPONSIVENESS,
                          t.cyan, cw, "%.2f x");
        /* WP-96b: Detector Sync as 3-way choice; the target slider only shows
         * in Manual, Auto shows a live status line. */
        drawParamControl(PL_PARAM_DETECTOR_SYNC_MODE, t.cyan, cw);
        {
            const int syncMode = static_cast<int>(
                values[PL_PARAM_DETECTOR_SYNC_MODE] + 0.5f);
            if (syncMode == PL_POLY_SYNC_MANUAL)
            {
                drawLabeledSlider("Sync Target", PL_PARAM_DETECTOR_SYNC_MS,
                                  t.cyan, cw, "%.0f ms");
            }
            else if (syncMode == PL_POLY_SYNC_AUTO)
            {
                const int src = static_cast<int>(
                    values[PL_PARAM_PITCH_SOURCE] + 0.5f);
                const int ref = static_cast<int>(
                    values[PL_PARAM_PITCH_REFERENCE] + 0.5f);
                const bool detNeeded =
                    !(src == PL_SRC_FREE || src == PL_SRC_FIXED_STACK
                      || ((src == PL_SRC_MIDI_MONO
                           || src == PL_SRC_MIDI_POLY)
                          && ref == PL_REF_FIXED_A4));
                char status[160];
                if (!detNeeded)
                    std::snprintf(status, sizeof(status),
                                  "Auto: 0 ms (not needed in Free / Fixed "
                                  "Stack / Fixed Root)");
                else
                {
                    const int det = static_cast<int>(
                        values[PL_PARAM_PITCH_DETECTOR] + 0.5f);
                    const int prof = static_cast<int>(
                        values[PL_PARAM_DETECTION_PROFILE] + 0.5f);
                    double autoMs = static_cast<double>(
                        pl_pitch_detect_nominal_sync_ms(
                            det, prof, values[PL_PARAM_PITCH_MIN_HZ]));
                    if (src == PL_SRC_REFERENCE)
                    {
                        const int rDet = static_cast<int>(
                            values[PL_PARAM_REF_PITCH_DETECTOR] + 0.5f);
                        const int rProf = static_cast<int>(
                            values[PL_PARAM_REF_DETECTION_PROFILE] + 0.5f);
                        const double rMs = static_cast<double>(
                            pl_pitch_detect_nominal_sync_ms(
                                rDet, rProf,
                                values[PL_PARAM_REF_PITCH_MIN_HZ]));
                        if (rMs > autoMs)
                            autoMs = rMs;
                    }
                    std::snprintf(status, sizeof(status),
                                  "Auto target: %.0f ms (0 ms extra if motor >= %.0f ms)",
                                  autoMs, autoMs);
                }
                ImGui::TextColored(toVec4(t.textSecond), "%s", status);
            }
        }
        drawLabeledSlider("Wet Attack Swell", PL_PARAM_WET_ATTACK_SWELL_MS,
                          t.cyan, cw, "%.0f ms");
    }
    endCard();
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
        return "Only when Formant != Off";
    case PL_PARAM_PITCH_REFERENCE:
        return "Only in MIDI Mono / MIDI Poly";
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

void PitchLabDpfUI::drawHelpModal()
{
    const Theme& t = theme();
    if (helpOpen_ && !ImGui::IsPopupOpen("Help##helpModal"))
        ImGui::OpenPopup("Help##helpModal");

    /* Paket I.4b: one-frame guard so the opening click does not immediately
     * count as a click outside the fresh modal. */
    const bool justOpened = helpJustOpened_;
    helpJustOpened_ = false;

    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float mw = std::min(600.0f, disp.x - 40.0f);
    const float mh = std::min(460.0f, disp.y - 40.0f);
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Appearing);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, toVec4(t.bgPanel));
    ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.borderStrong));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 16.0f));
    if (ImGui::BeginPopupModal("Help##helpModal", &helpOpen_,
                               ImGuiWindowFlags_NoResize
                                   | ImGuiWindowFlags_NoMove))
    {
        ImGui::TextColored(toVec4(t.cyan), "Help: %s", tabName(helpTab_));
        ImGui::TextColored(toVec4(t.textSecond), "%s", tabHelpSummary(helpTab_));
        ImGui::Dummy(ImVec2(0.0f, 4.0f));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        /* Paket I.4b: the bottom Close button is gone, so the body reclaims
         * that height and only keeps a clean 16 px bottom padding. */
        const float bodyH = std::max(120.0f,
                                     ImGui::GetContentRegionAvail().y - 16.0f);
        ImGui::BeginChild("##helpBody", ImVec2(0.0f, bodyH), false);
        /* Paket I.4: clean 12 px right gutter so cards never touch the
         * scrollbar. */
        const float cardW = std::max(200.0f,
                                     ImGui::GetContentRegionAvail().x - 12.0f);

        static const int kEngineIds[] = {
            PL_PARAM_ENGINE_MOTOR, PL_PARAM_FFT_SIZE, PL_PARAM_OVERSAMPLING,
            PL_PARAM_PSYNC_WINDOW_MS, PL_PARAM_MULTIRES_SHORT_FFT,
            PL_PARAM_MULTIRES_SPLIT_HZ
        };
        static const int kFormantIds[] = {
            PL_PARAM_FORMANT_MODE, PL_PARAM_FORMANT_MODEL, PL_PARAM_FORMANT_SHIFT,
            PL_PARAM_FORMANT_MIX, PL_PARAM_LPC_ORDER, PL_PARAM_BEATBOX_BYPASS
        };
        static const int kHarmonyIds[] = {
            PL_PARAM_HARMONY_KEY, PL_PARAM_HARMONY_SCALE,
            PL_PARAM_HARMONY_VOICING, PL_PARAM_HARMONY_TRACK,
            PL_PARAM_HARMONY_CHORD_HOLD, PL_PARAM_HARMONY_PULL_SEC,
            PL_PARAM_HARMONY_AVOID_LEAD, PL_PARAM_HARMONY_MOTION,
            PL_PARAM_HARMONY_SLOT_1,
            PL_PARAM_HARMONY_SLOT_2, PL_PARAM_HARMONY_SLOT_3,
            PL_PARAM_HARMONY_SLOT_4, PL_PARAM_HARMONY_SLOT_5,
            PL_PARAM_HARMONY_SLOT_6, PL_PARAM_HARMONY_SLOT_7,
            PL_PARAM_HARMONY_SLOT_8
        };
        static const int kHumanizeIds[] = {
            PL_PARAM_HUMANIZE_AMOUNT, PL_PARAM_HUMANIZE_TIMING_MS,
            PL_PARAM_HUMANIZE_DETUNE_CENTS, PL_PARAM_HUMANIZE_SCOOP,
            PL_PARAM_HUMANIZE_DYNAMICS, PL_PARAM_HUMANIZE_FORMANT_SPREAD
        };
        static const int kVoicesIds[] = {
            PL_PARAM_PITCH_SOURCE, PL_PARAM_PITCH_REFERENCE,
            PL_PARAM_FIXED_REFERENCE_NOTE, PL_PARAM_PITCH_SEMITONES,
            PL_PARAM_GLIDE_MS, PL_PARAM_PORTAMENTO_MODE,
            PL_PARAM_MAX_VOICES, PL_PARAM_VOICE_UNISON, PL_PARAM_VOICE_MIX,
            PL_PARAM_SPREAD, PL_PARAM_DRY_WET,
            PL_PARAM_CHOIR_BASS_DB, PL_PARAM_CHOIR_AIR_DB
        };
        static const int kMidiIds[] = {
            PL_PARAM_PITCH_WHEEL_RANGE, PL_PARAM_VELOCITY_DEPTH,
            PL_PARAM_MOD_DEPTH_CENTS, PL_PARAM_AFTERTOUCH_MODE,
            PL_PARAM_MIDI_OUT_ENABLED, PL_PARAM_BEND_RANGE,
            PL_PARAM_VELOCITY_FLOOR, PL_PARAM_VELOCITY_CEILING
        };
        static const int kDetectIds[] = {
            PL_PARAM_PITCH_DETECTOR, PL_PARAM_A4, PL_PARAM_PITCH_MIN_HZ,
            PL_PARAM_PITCH_MAX_HZ, PL_PARAM_CONFIDENCE_GATE,
            PL_PARAM_PITCH_THRESHOLD, PL_PARAM_TRACKING_RESPONSIVENESS,
            PL_PARAM_DETECTION_PROFILE, PL_PARAM_LEVEL_GATE_DB,
            PL_PARAM_DETECTOR_SYNC_MODE, PL_PARAM_DETECTOR_SYNC_MS,
            PL_PARAM_WET_ATTACK_SWELL_MS, PL_PARAM_REF_PITCH_DETECTOR,
            PL_PARAM_REF_DETECTION_PROFILE, PL_PARAM_REF_PITCH_MIN_HZ,
            PL_PARAM_REF_PITCH_MAX_HZ, PL_PARAM_REF_LEVEL_GATE_DB
        };

        const int* ids = kEngineIds;
        int count = static_cast<int>(sizeof(kEngineIds) / sizeof(kEngineIds[0]));
        if (helpTab_ == DeckFormant)
        {
            ids = kFormantIds;
            count = static_cast<int>(sizeof(kFormantIds) / sizeof(kFormantIds[0]));
        }
        else if (helpTab_ == DeckHarmony)
        {
            ids = kHarmonyIds;
            count = static_cast<int>(sizeof(kHarmonyIds) / sizeof(kHarmonyIds[0]));
        }
        else if (helpTab_ == DeckHumanize)
        {
            ids = kHumanizeIds;
            count = static_cast<int>(sizeof(kHumanizeIds) / sizeof(kHumanizeIds[0]));
        }
        else if (helpTab_ == DeckVoices)
        {
            ids = kVoicesIds;
            count = static_cast<int>(sizeof(kVoicesIds) / sizeof(kVoicesIds[0]));
        }
        else if (helpTab_ == DeckMidi)
        {
            ids = kMidiIds;
            count = static_cast<int>(sizeof(kMidiIds) / sizeof(kMidiIds[0]));
        }
        else if (helpTab_ == DeckDetection)
        {
            ids = kDetectIds;
            count = static_cast<int>(sizeof(kDetectIds) / sizeof(kDetectIds[0]));
        }

        auto drawHelpCard = [&](int idx) {
            const PL_ParamDesc* d = pl_params_at(idx);
            if (d == nullptr)
                return;
            char val[64];
            paramValueText(idx, val, sizeof(val));

            ImGui::PushID(idx);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgPanel));
            ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 11.0f));
            const bool cardOpen = ImGui::BeginChild(
                "##helpCard", ImVec2(cardW, 0.0f),
                ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            if (cardOpen)
            {
                ImGui::TextColored(toVec4(t.cyan), "%s", d->label);
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::TextColored(toVec4(t.textMuted), "%s", d->id);

                const float right = ImGui::GetCursorPosX()
                                  + ImGui::GetContentRegionAvail().x;
                const float bw = textWidth(val, 10.5f, monoFont()) + 10.0f;
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f,
                                         right - bw));
                ImDrawList* cdl = ImGui::GetWindowDrawList();
                const ImVec2 badgePos = ImGui::GetCursorScreenPos();
                badge(cdl, ImVec2(badgePos.x, badgePos.y - 1.0f), val, t.text,
                      t.bgElevated, t.border, 18.0f);
                ImGui::Dummy(ImVec2(bw, 18.0f));

                const RichHelpText rh = paramHelpText(idx);
                ImGui::PushTextWrapPos(right);
                ImGui::TextColored(toVec4(t.textSecond), "%s", rh.detail);
                ImGui::PopTextWrapPos();
                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                ImGui::TextColored(toVec4(t.textMuted), "%s",
                                   paramContextHint(idx));

                const char* autoTxt = d->automatable ? "Live Auto" : "Live Ctrl";
                const float aw = ImGui::CalcTextSize(autoTxt).x;
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f,
                                         right - aw));
                ImGui::TextColored(toVec4(d->automatable ? t.amber : t.cyan),
                                   "%s", autoTxt);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
            ImGui::PopID();
            ImGui::Dummy(ImVec2(0.0f, 8.0f));
        };

        for (int i = 0; i < count; ++i)
            drawHelpCard(ids[i]);

        if (helpTab_ == DeckEngine)
        {
            const char* val = "?";
            if (plugin != nullptr)
            {
                const int m = plugin->uiPhaseLock();
                val = (m == 0) ? "Off" : (m == 1 ? "Phase-Lock" : "Region");
            }
            ImGui::PushID("phaseHelpCard");
            ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgPanel));
            ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 11.0f));
            const bool phaseCardOpen = ImGui::BeginChild(
                "##helpPhase", ImVec2(cardW, 0.0f),
                ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
            if (phaseCardOpen)
            {
                ImGui::TextColored(toVec4(t.cyan), "Phase-Lock");
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::TextColored(toVec4(t.textMuted), "uiPhaseLock");
                const float right = ImGui::GetCursorPosX()
                                  + ImGui::GetContentRegionAvail().x;
                const float bw = textWidth(val, 10.5f, monoFont()) + 10.0f;
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f,
                                         right - bw));
                ImDrawList* cdl = ImGui::GetWindowDrawList();
                const ImVec2 badgePos = ImGui::GetCursorScreenPos();
                badge(cdl, ImVec2(badgePos.x, badgePos.y - 1.0f), val, t.text,
                      t.bgElevated, t.border, 18.0f);
                ImGui::Dummy(ImVec2(bw, 18.0f));
                ImGui::PushTextWrapPos(right);
                ImGui::TextColored(toVec4(t.textSecond),
                    "It removes the hollow, smeared texture that a plain "
                    "vocoder adds to sustained notes. It is saved with the "
                    "plugin state and is not a host parameter, so the A/B null "
                    "stays untouched.");
                ImGui::PopTextWrapPos();
                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                ImGui::TextColored(toVec4(t.textMuted),
                                   "Saved with plugin state · Not a host parameter");
                const float aw = ImGui::CalcTextSize("Live Ctrl").x;
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f,
                                         right - aw));
                ImGui::TextColored(toVec4(t.cyan), "Live Ctrl");
            }
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
            ImGui::PopID();
        }

        ImGui::EndChild();

        /* Paket I.4b: the title-bar × (p_open) plus click-outside and Escape
         * close the modal; the old bottom Close button is removed. */
        const ImVec2 wpos = ImGui::GetWindowPos();
        const ImVec2 wsize = ImGui::GetWindowSize();
        const bool clickedOutside =
            !justOpened
            && (ImGui::IsMouseClicked(ImGuiMouseButton_Left)
                || ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            && !ImGui::IsMouseHoveringRect(
                   wpos, ImVec2(wpos.x + wsize.x, wpos.y + wsize.y), false);
        const bool escaped = ImGui::IsKeyPressed(ImGuiKey_Escape);
        if (!helpOpen_ || clickedOutside || escaped)
        {
            helpOpen_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

void PitchLabDpfUI::drawMatrixModal()
{
    const Theme& t = theme();
    if (matrixOpen_ && !ImGui::IsPopupOpen("Parameter Matrix##matrixModal"))
        ImGui::OpenPopup("Parameter Matrix##matrixModal");

    /* Paket I.4b: one-frame guard for the opening click. */
    const bool justOpened = matrixJustOpened_;
    matrixJustOpened_ = false;

    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float mw = std::min(880.0f, disp.x - 40.0f);
    const float mh = std::min(500.0f, disp.y - 40.0f);
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Appearing);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, toVec4(t.bgPanel));
    ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.borderStrong));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 16.0f));
    if (ImGui::BeginPopupModal("Parameter Matrix##matrixModal", &matrixOpen_,
                               ImGuiWindowFlags_NoResize
                                   | ImGuiWindowFlags_NoMove))
    {
        ImGui::TextColored(toVec4(t.cyan),
                           "Parameter Matrix (%d Host Parameters)", PL_PARAM_COUNT);
        ImGui::SameLine();
        if (ImGui::Button("Reset All"))
        {
            for (int i = 0; i < PL_PARAM_COUNT; ++i)
            {
                const PL_ParamDesc* d = pl_params_at(i);
                if (d != nullptr)
                    setParamValue(i, static_cast<float>(d->def));
            }
        }
        ImGui::Separator();

        /* Paket I.4b: reclaimed Close-button height, clean bottom padding. */
        const float tableH = std::max(180.0f,
                                      ImGui::GetContentRegionAvail().y - 16.0f);
        if (ImGui::BeginTable("##matrix", 6,
                ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                ImVec2(0.0f, tableH)))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 150.0f);
            ImGui::TableSetupColumn("Label", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableSetupColumn("Range", ImGuiTableColumnFlags_WidthFixed, 120.0f);
            ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 110.0f);
            ImGui::TableSetupColumn("Reset", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableHeadersRow();

            for (int i = 0; i < PL_PARAM_COUNT; ++i)
            {
                const PL_ParamDesc* d = pl_params_at(i);
                if (d == nullptr)
                    continue;
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextColored(toVec4(paramEnabled(i) ? t.textSecond
                                                          : t.textMuted),
                                   "%s", d->id);
                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(d->label);
                ImGui::TableSetColumnIndex(2);
                {
                    const char* ty = (d->type == PL_PARAM_FLOAT) ? "Float"
                                   : (d->type == PL_PARAM_INT) ? "Int"
                                   : (d->type == PL_PARAM_CHOICE) ? "Choice"
                                   : "Bool";
                    ImGui::TextColored(toVec4(t.textMuted), "%s", ty);
                }
                ImGui::TableSetColumnIndex(3);
                {
                    char rng[64];
                    if (d->type == PL_PARAM_CHOICE)
                        std::snprintf(rng, sizeof(rng), "%d choices", d->nChoices);
                    else if (d->type == PL_PARAM_BOOL)
                        std::snprintf(rng, sizeof(rng), "Off / On");
                    else
                        std::snprintf(rng, sizeof(rng), "%.1f .. %.1f", d->min, d->max);
                    ImGui::TextColored(toVec4(t.textMuted), "%s", rng);
                }
                ImGui::TableSetColumnIndex(4);
                if (d->type == PL_PARAM_CHOICE)
                    ImGui::TextColored(toVec4(t.text), "%s", choiceLabel(i));
                else if (d->type == PL_PARAM_BOOL)
                    ImGui::TextColored(toVec4(t.text), "%s",
                                       values[i] > 0.5f ? "On" : "Off");
                else if (d->type == PL_PARAM_INT
                         && i >= PL_PARAM_STACK_SLOT_1
                         && i <= PL_PARAM_STACK_SLOT_8)
                {
                    char slot[16];
                    stackSlotLabel(static_cast<int>(
                        std::lround(values[i])), slot, sizeof(slot));
                    ImGui::TextColored(toVec4(t.text), "%s", slot);
                }
                else
                    ImGui::TextColored(toVec4(t.text), "%.2f", values[i]);
                ImGui::TableSetColumnIndex(5);
                ImGui::PushID(i);
                if (ImGui::SmallButton("Reset"))
                    setParamValue(i, static_cast<float>(d->def));
                ImGui::PopID();
            }
            ImGui::EndTable();
        }

        /* Paket I.4b: × in the title bar, click-outside and Escape close the
         * modal; no bottom Close button. */
        const ImVec2 wpos = ImGui::GetWindowPos();
        const ImVec2 wsize = ImGui::GetWindowSize();
        const bool clickedOutside =
            !justOpened
            && (ImGui::IsMouseClicked(ImGuiMouseButton_Left)
                || ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            && !ImGui::IsMouseHoveringRect(
                   wpos, ImVec2(wpos.x + wsize.x, wpos.y + wsize.y), false);
        const bool escaped = ImGui::IsKeyPressed(ImGuiKey_Escape);
        if (!matrixOpen_ || clickedOutside || escaped)
        {
            matrixOpen_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

// ---------------------------------------------------------------------------
// WP-94: Presets modal
// ---------------------------------------------------------------------------
void PitchLabDpfUI::drawPresetsModal()
{
    const Theme& t = theme();
    if (presetsOpen_ && !ImGui::IsPopupOpen("Presets##presetsModal"))
        ImGui::OpenPopup("Presets##presetsModal");

    const bool justOpened = presetsJustOpened_;
    presetsJustOpened_ = false;

    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float mw = std::min(780.0f, disp.x - 40.0f);
    const float mh = std::min(480.0f, disp.y - 40.0f);
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(mw, mh), ImGuiCond_Appearing);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, toVec4(t.bgPanel));
    ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.borderStrong));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 16.0f));

    if (ImGui::BeginPopupModal("Presets##presetsModal", &presetsOpen_,
                               ImGuiWindowFlags_NoResize
                                   | ImGuiWindowFlags_NoMove))
    {
        const int count = static_cast<int>(presetMgr_.presets().size());
        if (presetModalSelected_ >= count)
            presetModalSelected_ = count - 1;
        if (presetModalSelected_ < 0 && count > 0
            && presetModalSubMode_ == ModalNormal)
            presetModalSelected_ = 0;

        const float availW = ImGui::GetContentRegionAvail().x;
        const float contentH = std::max(160.0f,
                                        ImGui::GetContentRegionAvail().y - 8.0f);
        const float leftW = std::max(180.0f, availW * 0.52f - 6.0f);
        const float rightW = std::max(180.0f, availW - leftW - 8.0f);

        /* ---- Left column: sorted preset list ---------------------------- */
        ImGui::BeginChild("##presetListCol", ImVec2(leftW, contentH), false);
        ImGui::TextColored(toVec4(t.cyan), "Presets (%d)", count);
        ImGui::Separator();

        const float listH = std::max(100.0f,
            ImGui::GetContentRegionAvail().y - 4.0f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgInput));
        ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
        ImGui::BeginChild("##presetList", ImVec2(0.0f, listH),
                          ImGuiChildFlags_Borders);
        for (int i = 0; i < count; ++i)
        {
            const DpfPreset& preset = presetMgr_.presets()[static_cast<std::size_t>(i)];
            const bool isSelected = (i == presetModalSelected_);
            const bool isActive = !activePresetName_.empty()
                && DpfPresetManager::equalsIgnoreCase(preset.name,
                                                      activePresetName_);
            ImGui::PushID(i);
            if (ImGui::Selectable(preset.name.c_str(), isSelected,
                                  ImGuiSelectableFlags_AllowDoubleClick))
            {
                presetModalSelected_ = i;
                presetModalSubMode_ = ModalNormal;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                {
                    activatePreset(i);
                    presetsOpen_ = false;
                    presetModalOpenedFromPlus_ = false;
                    ImGui::CloseCurrentPopup();
                }
            }
            if (isActive)
            {
                ImGui::SameLine();
                ImGui::TextColored(toVec4(t.cyan), "[Active]");
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        ImGui::EndChild();

        ImGui::SameLine(0.0f, 8.0f);

        /* ---- Right column ----------------------------------------------- */
        ImGui::BeginChild("##presetInfoCol", ImVec2(rightW, contentH), false);

        const DpfPreset* const sel = selectedPreset();

        if (presetModalSubMode_ == ModalNormal)
        {
            if (sel == nullptr)
            {
                ImGui::TextColored(toVec4(t.textMuted),
                                   "Select a preset to inspect its settings.");
            }
            else
            {
                auto modifiedText = [](const std::string& iso) {
                    if (iso.size() >= 16 && iso[10] == 'T')
                        return iso.substr(0, 10) + " " + iso.substr(11, 5)
                             + " UTC";
                    return iso.empty() ? std::string("unknown") : iso;
                };

                ImGui::PushStyleColor(ImGuiCol_ChildBg, toVec4(t.bgInput));
                ImGui::PushStyleColor(ImGuiCol_Border, toVec4(t.border));
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 3.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                                    ImVec2(12.0f, 10.0f));
                ImGui::BeginChild("##presetInfoBox", ImVec2(0.0f, 252.0f),
                                  ImGuiChildFlags_Borders);
                ImGui::TextColored(toVec4(t.cyan), "%s", sel->name.c_str());

                char meta[192];
                std::snprintf(meta, sizeof(meta),
                              "Modified: %s  ·  Latency: %.1f ms (%u smp @ %.1f kHz)",
                              modifiedText(sel->meta.modifiedUtc).c_str(),
                              sel->meta.latencyMs,
                              static_cast<unsigned>(sel->meta.latencySamples),
                              sel->meta.sampleRate / 1000.0);
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(toVec4(t.textMuted), "%s", meta);
                ImGui::PopTextWrapPos();
                ImGui::Separator();

                auto choiceText = [](int index, float value) -> const char* {
                    const PL_ParamDesc* const d = pl_params_at(index);
                    if (d == nullptr || d->type != PL_PARAM_CHOICE)
                        return "-";
                    const long ci = std::lround(value);
                    const char* const label = pl_params_choice_label(
                        static_cast<PL_ParamId>(index), static_cast<int>(ci));
                    return (label != nullptr) ? label : "-";
                };

                char offsetText[32];
                std::snprintf(offsetText, sizeof(offsetText), "%+.2f st",
                              sel->params[PL_PARAM_PITCH_SEMITONES]);
                char dryWetText[32];
                std::snprintf(dryWetText, sizeof(dryWetText), "%.0f %%",
                              sel->params[PL_PARAM_DRY_WET]);
                char humanizeText[32];
                std::snprintf(humanizeText, sizeof(humanizeText), "%.0f %%",
                              sel->params[PL_PARAM_HUMANIZE_AMOUNT]);
                char rangeText[48];
                std::snprintf(rangeText, sizeof(rangeText), "%.0f - %.0f Hz",
                              sel->params[PL_PARAM_PITCH_MIN_HZ],
                              sel->params[PL_PARAM_PITCH_MAX_HZ]);

                struct Fact
                {
                    const char* key;
                    const char* value;
                };
                const Fact facts[8] = {
                    { "Pitch Mode", choiceText(PL_PARAM_PITCH_SOURCE,
                                               sel->params[PL_PARAM_PITCH_SOURCE]) },
                    { "Offset", offsetText },
                    { "Pitch Engine", choiceText(PL_PARAM_ENGINE_MOTOR,
                                                 sel->params[PL_PARAM_ENGINE_MOTOR]) },
                    { "Formant", choiceText(PL_PARAM_FORMANT_MODE,
                                            sel->params[PL_PARAM_FORMANT_MODE]) },
                    { "Beatbox Bypass", choiceText(PL_PARAM_BEATBOX_BYPASS,
                                                   sel->params[PL_PARAM_BEATBOX_BYPASS]) },
                    { "Dry/Wet", dryWetText },
                    { "Humanize", humanizeText },
                    { "Pitch Range", rangeText },
                };

                if (ImGui::BeginTable("##presetFacts", 2,
                        ImGuiTableFlags_SizingStretchProp))
                {
                    ImGui::TableSetupColumn("##factKey",
                                            ImGuiTableColumnFlags_WidthFixed,
                                            112.0f);
                    ImGui::TableSetupColumn("##factValue",
                                            ImGuiTableColumnFlags_WidthStretch);
                    for (const Fact& fact : facts)
                    {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextColored(toVec4(t.textMuted), "%s", fact.key);
                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextColored(toVec4(t.text), "%s", fact.value);
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(2);

                ImGui::Dummy(ImVec2(0.0f, 4.0f));
                const bool hasSelection = (sel != nullptr);

                if (!hasSelection) ImGui::BeginDisabled();
                if (ImGui::Button("OK"))
                {
                    activatePreset(presetModalSelected_);
                    presetsOpen_ = false;
                    presetModalOpenedFromPlus_ = false;
                    ImGui::CloseCurrentPopup();
                }
                if (!hasSelection) ImGui::EndDisabled();

                ImGui::SameLine();
                if (ImGui::Button("New Preset"))
                {
                    presetModalSubMode_ = ModalCreate;
                    presetNameBuf_[0] = '\0';
                    presetModalFocusInput_ = true;
                    presetModalOpenedFromPlus_ = false;
                }

                ImGui::SameLine();
                if (!hasSelection) ImGui::BeginDisabled();
                if (ImGui::Button("Rename"))
                {
                    presetModalSubMode_ = ModalRename;
                    std::snprintf(presetNameBuf_, sizeof(presetNameBuf_), "%s",
                                  sel->name.c_str());
                    presetModalFocusInput_ = true;
                    presetModalOpenedFromPlus_ = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Duplicate"))
                {
                    std::string newName;
                    if (presetMgr_.duplicatePreset(sel->name, &newName))
                        presetModalSelected_ = presetMgr_.indexOf(newName);
                }
                ImGui::SameLine();
                if (ImGui::Button("Delete"))
                {
                    const std::string deleted = sel->name;
                    if (presetMgr_.deletePreset(deleted))
                    {
                        if (DpfPresetManager::equalsIgnoreCase(activePresetName_,
                                                               deleted))
                        {
                            activePresetName_.clear();
                            setState("activePreset", "");
                        }
                        const int remain =
                            static_cast<int>(presetMgr_.presets().size());
                        presetModalSelected_ = (remain > 0)
                            ? clampi(presetModalSelected_, 0, remain - 1)
                            : -1;
                    }
                }
                if (!hasSelection) ImGui::EndDisabled();
            }
        }
        else
        {
            const bool creating = (presetModalSubMode_ == ModalCreate);
            ImGui::TextColored(toVec4(t.cyan), "%s",
                               creating ? "Create New Preset" : "Rename Preset");

            if (presetModalFocusInput_)
            {
                ImGui::SetKeyboardFocusHere();
                presetModalFocusInput_ = false;
            }

            const bool enter = ImGui::InputText("##presetNameInput",
                                                presetNameBuf_,
                                                sizeof(presetNameBuf_),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
            const std::string trimmed = DpfPresetManager::trim(presetNameBuf_);
            const bool empty = trimmed.empty();
            const bool exists = !empty
                && presetMgr_.nameExistsCaseInsensitive(trimmed);
            const bool valid = !empty && !exists;

            if (exists)
                ImGui::TextColored(toVec4(t.rose),
                                   "A preset with this name already exists.");
            else if (empty)
                ImGui::TextColored(toVec4(t.textMuted),
                                   "Enter a non-empty preset name.");
            else
                ImGui::TextColored(toVec4(t.emerald), "Name is available.");

            bool doOk = (enter && valid);
            if (!valid) ImGui::BeginDisabled();
            if (ImGui::Button("OK")) doOk = true;
            if (!valid) ImGui::EndDisabled();
            ImGui::SameLine();
            bool doCancel = ImGui::Button("Cancel");

            if (doCancel)
            {
                if (presetModalOpenedFromPlus_)
                {
                    presetsOpen_ = false;
                    presetModalOpenedFromPlus_ = false;
                    ImGui::CloseCurrentPopup();
                }
                else
                    presetModalSubMode_ = ModalNormal;
            }
            else if (doOk && valid)
            {
                if (creating)
                {
                    const uint32_t latency = (plugin != nullptr)
                        ? plugin->uiReportedLatency() : 0u;
                    double sampleRate = (plugin != nullptr)
                        ? plugin->uiSampleRate() : 48000.0;
                    if (!(sampleRate > 0.0))
                        sampleRate = 48000.0;

                    DpfPresetMeta meta;
                    meta.modifiedUtc = DpfPresetManager::nowUtcIso8601();
                    meta.latencySamples = latency;
                    meta.latencyMs = 1000.0 * static_cast<double>(latency)
                                   / sampleRate;
                    meta.sampleRate = sampleRate;

                    const int phaseLock = (plugin != nullptr)
                        ? plugin->uiPhaseLock() : 1;
                    if (presetMgr_.saveAs(trimmed, values, phaseLock, meta))
                    {
                        activePresetName_ = trimmed;
                        setState("activePreset", activePresetName_.c_str());
                        presetModalSelected_ = presetMgr_.indexOf(trimmed);
                        if (presetModalOpenedFromPlus_)
                        {
                            presetsOpen_ = false;
                            presetModalOpenedFromPlus_ = false;
                            ImGui::CloseCurrentPopup();
                        }
                        else
                            presetModalSubMode_ = ModalNormal;
                    }
                }
                else if (sel != nullptr)
                {
                    const std::string oldName = sel->name;
                    if (presetMgr_.renamePreset(oldName, trimmed))
                    {
                        if (DpfPresetManager::equalsIgnoreCase(
                                activePresetName_, oldName))
                        {
                            activePresetName_ = trimmed;
                            setState("activePreset", activePresetName_.c_str());
                        }
                        presetModalSelected_ = presetMgr_.indexOf(trimmed);
                        presetModalSubMode_ = ModalNormal;
                    }
                }
            }
        }

        ImGui::EndChild();

        /* ---- Close guard ------------------------------------------------ */
        const ImVec2 wpos = ImGui::GetWindowPos();
        const ImVec2 wsize = ImGui::GetWindowSize();
        const bool clickedOutside =
            !justOpened
            && presetModalSubMode_ == ModalNormal
            && (ImGui::IsMouseClicked(ImGuiMouseButton_Left)
                || ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            && !ImGui::IsMouseHoveringRect(
                   wpos, ImVec2(wpos.x + wsize.x, wpos.y + wsize.y), false);
        const bool escaped = ImGui::IsKeyPressed(ImGuiKey_Escape);
        bool escapedHandled = false;
        if (escaped && presetModalSubMode_ != ModalNormal)
        {
            escapedHandled = true;
            if (presetModalOpenedFromPlus_)
            {
                presetsOpen_ = false;
                presetModalOpenedFromPlus_ = false;
                ImGui::CloseCurrentPopup();
            }
            else
                presetModalSubMode_ = ModalNormal;
        }

        if (!presetsOpen_ || clickedOutside
            || (escaped && !escapedHandled))
        {
            presetsOpen_ = false;
            presetModalOpenedFromPlus_ = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

// ---------------------------------------------------------------------------
// Root frame
// ---------------------------------------------------------------------------
void PitchLabDpfUI::buildUi()
{
    ImGuiIO& io = ImGui::GetIO();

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

    drawHelpModal();
    drawMatrixModal();
    drawPresetsModal();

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
    glUseProgram(0);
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
    if (ImDrawData* const drawData = ImGui::GetDrawData())
        ImGui_ImplOpenGL3_RenderDrawData(drawData);

#ifdef DGL_USE_OPENGL3
    glUseProgram(gl3.program);
#endif
}

void PitchLabDpfUI::uiIdle()
{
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

    /* The 16 ms window timer fires slightly before the exact 16.67 ms
     * budget; a 1 ms tolerance prevents a 30 Hz beat (every second tick). */
    if (now - lastRepaintTime_ >= kFrameIntervalSec - 0.001)
    {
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
    if (context == nullptr) return false;
    ImGui::SetCurrentContext(context);
    applyModifiers(ev.mod);
    handleKey(ev.key, ev.press);
    requestThrottledRepaint();
    return true;
}

bool PitchLabDpfUI::onCharacterInput(const CharacterInputEvent& ev)
{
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
        applySavedWindowSize();
    }
    else if (std::strcmp(key, "uiHeight") == 0)
    {
        savedH_ = clampi(parsed, 640, 2160);
        applySavedWindowSize();
    }
    else if (std::strcmp(key, "uiStageTab") == 0)
    {
        savedStageTab_ = clampi(parsed, 0, 3);
        viz_.setTab(savedStageTab_);
    }
    else if (std::strcmp(key, "uiDeckTab") == 0)
    {
        savedDeckTab_ = clampi(parsed, 0, 6);
        deckTab_ = savedDeckTab_;
    }
    else if (std::strcmp(key, "uiDeckCollapsed") == 0)
    {
        savedDeckCollapsed_ = clampi(parsed, 0, 1);
        deckCollapsed_ = (savedDeckCollapsed_ != 0);
    }
    else
        return;  /* parameter / schema states: nothing to apply here */

    requestThrottledRepaint();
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
