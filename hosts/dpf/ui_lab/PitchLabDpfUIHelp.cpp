/*
 * PitchLab - DPF Lab UI help: shared ui_detail definitions and modals.
 *
 * WP-106: structural split of the former single-file UI implementation.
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
#include "pl_harmony.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"

namespace pldpf {
namespace ui_detail {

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
    case 7: return "Freeze & Env";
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
    case 6: return "Pitch detection, gating and tracking.";
    default: return "Audio Freeze loop, capture modes and MIDI note ADSR.";
    }
}
/* Rich quick-help text for every host parameter. */
RichHelpText paramHelpText(int index)
{
    switch (index)
    {
    case PL_PARAM_PITCH_SEMITONES:
        return { "Shifts the whole voice by a fixed number of semitones.",
                 "Turn it up to transpose higher or down to transpose lower in "
                 "musical half-steps. Twelve semitones are one octave; small "
                 "values create tight harmonies or deliberate detune. Drags "
                 "snap to whole semitones; hold Shift or Ctrl for fine cent "
                 "tuning, and type or use the arrow keys for exact values." };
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
    case PL_PARAM_MIDI_OUT_MODE:
        return {"Chooses how PitchLab sends the generated notes to MIDI.",
                "Pitch Detect keeps the classic monophonic MIDI stream on "
                "Channel 1, bit-identical to earlier versions. Voices (MIDI) "
                "sends all up to 16 voices as standard polyphonic MIDI on "
                "Channel 1 with no per-voice bend. Voices (MPE) uses the MPE "
                "Lower Zone: Channel 1 is the master channel (with the RPN 6 "
                "zone handshake) and Channels 2-16 carry up to 15 independent "
                "voices with per-voice pitch bend and CC74 timbre. When all 16 "
                "voices sound, the upper voice is clipped and the card warns "
                "you; compatible with Bitwig and other MPE synths."};
    case PL_PARAM_MPE_OUT_BEND_RANGE:
        return {"Sets the per-voice pitch-bend range for Voices (MPE) output.",
                "1..96 semitones, default 48 semitones. It is announced to the "
                "host and receiving synth via MPE RPN 0 on the member "
                "channels, so micro-pitch and wide slides decode at the "
                "correct scale. It has no effect on audio and does not touch "
                "the classic 2-semitone MIDI Out Bend."};
    case PL_PARAM_MPE_IN_MODE:
        return {"Chooses how PitchLab interprets incoming MPE and CLAP note expressions.",
                "Auto listens for the MPE Configuration Message on Channel 1 "
                "and keeps ordinary MIDI bit-identical. MPE 48, 24 and 12 st "
                "force the Lower Zone on Channels 2-16 with that per-voice "
                "bend range, so MPE clips recorded without a handshake still "
                "play at the right pitch."};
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
                 "Target Note follows the live pitch detection, shaped by "
                 "Pitch Snap and Pitch Pull. Fixed Root compares against the "
                 "root note with no pitch detection at all." };
    case PL_PARAM_HARMONY_TRACK:
        return { "Blends between the singer's expression and exact tuning.",
                 "Works across Scale, MIDI Chord, and MIDI Mono/Poly Target "
                 "Note. 0 % follows vibrato and scoops for a natural choir; "
                 "100 % locks every voice to equal temperament for a tight, "
                 "produced sound." };
    case PL_PARAM_HARMONY_PULL_SEC:
        return { "Adds a slow intonation gravity toward the sung note.",
                 "Works across Scale, MIDI Chord, and MIDI Mono/Poly Target "
                 "Note. Off leaves every voice where it is. 0.2..4 s is the "
                 "time constant: fast vibrato passes through almost "
                 "untouched, while a steady sharp or flat drift is gently "
                 "pulled back to pitch." };
    case PL_PARAM_GLIDE_MS:
        return { "Sets how smoothly the voice slides, 0..3000 ms.",
                 "0 ms snaps instantaneously in every mode, including Scale "
                 "and MIDI Chord. Values above 0 only glide when Portamento "
                 "is Legato or Always; it shapes note slides, Harmony moves "
                 "and Free-mode pitch moves. In Target Note the live vocal "
                 "pitch tracking locks immediately instead of dragging behind "
                 "Glide." };
    case PL_PARAM_MAX_VOICES:
        return { "Limits how many notes can sound at the same time.",
                 "More voices allow richer chords but cost more CPU. Older "
                 "notes are stolen gracefully when the limit is reached." };
    case PL_PARAM_VOICE_MIX:
        return { "Chooses how the voices are summed in level.",
                 "1/N is phase-coherent headroom: it stays level-neutral for "
                 "coherent chords but gets quieter on decorrelated 16-voice "
                 "engines. 1/sqrt(N) keeps constant power for decorrelated "
                 "choruses and unison. Auto AGC matches the dry loudness "
                 "automatically. It changes gain, not tuning." };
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
    case PL_PARAM_FORMANT_LOOKAHEAD:
        return { "Centers LPC formant analysis on the audio (+6.7 ms).",
                 "Adds a centered whitening lookahead on WSOLA, PSOLA, "
                 "Pitch-Sync FFT and Multi-Res FFT for crisp rapid speech "
                 "formants. Off = 0 ms extra latency; ignored by Phase "
                 "Vocoder." };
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
    case PL_PARAM_HARMONY_CHORD_HOLD:
        return { "Keeps the recognised MIDI chord after you release the keys.",
                 "On holds the last chord until the next one is played, so the "
                 "choir keeps singing through short gaps. Off releases the "
                 "harmony voices smoothly as soon as the chord ends." };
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
    case PL_PARAM_HARMONY_SLOT_9:
    case PL_PARAM_HARMONY_SLOT_10:
    case PL_PARAM_HARMONY_SLOT_11:
    case PL_PARAM_HARMONY_SLOT_12:
    case PL_PARAM_HARMONY_SLOT_13:
    case PL_PARAM_HARMONY_SLOT_14:
    case PL_PARAM_HARMONY_SLOT_15:
    case PL_PARAM_HARMONY_SLOT_16:
        return { "Assigns a vocal register to this Custom Choir slot.",
                 "Bass G1-D3, Baritone E2-A3, Tenor A2-F4, Alto F3-D5 and "
                 "Soprano C4-F6 stay in their fixed ranges. Follow slots move "
                 "a third or fifth around the melody. Off leaves the slot "
                 "silent. Custom Choir supports up to 16 slots." };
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
    case PL_PARAM_HUMANIZE_RETRIGGER_MS:
        return { "Re-triggers onset scoop and drift after an unvoiced pause.",
                 "0 ms (Off) never retriggers on singing pauses. Values from "
                 "5..200 ms set how long the input must stay unvoiced before "
                 "the next voiced attack starts a fresh onset scoop, drift "
                 "and formant jitter in all pitch modes (0 ms extra latency)." };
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
    /* WP-110b: Voice Character im Humanizer (per-Stimme + Registerbias). */
    case PL_PARAM_VOICE_CHARACTER:
        return { "Per-voice singer timbre inside the Humanizer.",
                 "Coupled to Humanize Amount (effect = Humanize Amount x "
                 "Voice Character), it draws deterministic per-voice random "
                 "tilt, breath and chest grit, so Unison and Fixed Stack fan "
                 "out into distinct singers instead of one doubled timbre. "
                 "On top comes a register bias: basses get a firmer gritty "
                 "glottal tilt and subtle fry, sopranos a rounder tilt plus a "
                 "voiced-gated 2-6.5 kHz air band. Active in Formant Preserve "
                 "and Flat across all 5 engines (Phase Vocoder, WSOLA, PSOLA, "
                 "Pitch-Sync FFT and Multi-Res FFT), adds 0 ms latency; "
                 "0 % (or Humanize Amount 0 %, or Formant "
                 "Off) is a bit-identical bypass." };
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
    /* WP-114b: Audio Freeze / Playable Vocal Synth & per-voice ADSR. */
    case PL_PARAM_FREEZE_ACTIVE:
        return { "Hold-to-Sample trigger for the Audio Freeze loop.",
                 "Hold for at least 180 ms to sample the live input; release "
                 "to commit and loop it (up to 8 s auto-commit). A short tap "
                 "clears a frozen loop, or does nothing while live. The same "
                 "gesture works from the DAW parameter, the UI buttons, CC64 "
                 "when Sustain Mode = Freeze, and the dedicated Freeze CC. Off "
                 "is a bit-identical bypass with 0 ms extra latency." };
    case PL_PARAM_FREEZE_MODE:
        return { "Chooses the seamless loop algorithm.",
                 "Smooth Pad (default) plays wandering phase-aligned "
                 "overlapping Hann grains with per-grain RMS levelling; Phase "
                 "Loop is a forward center-aligned phase-matched loop; "
                 "Ping-Pong alternates forward and reverse with center-aligned "
                 "turnarounds. All three use an exact energy-preserving "
                 "crossfade. Switched live without rebuild or extra latency." };
    case PL_PARAM_FREEZE_PITCH_FOLLOW:
        return { "Chooses whether the frozen vowel follows the live melody.",
                 "Frozen keeps the captured vowel at its recorded pitch. Live "
                 "Input feeds the live microphone to the detector and "
                 "transposes the frozen vowel to your live notes across Scale, "
                 "MIDI Chord, Free, Fixed Stack, MIDI Mono/Poly and Sidechain." };
    case PL_PARAM_FREEZE_XFADE_PCT:
        return { "Sets the loop crossfade width as a % of the captured loop.",
                 "2..50 % (default 30 %). Smooth Pad maps this smoothly to a "
                 "grain hop of 25..90 ms; Phase Loop and Ping-Pong scale the "
                 "overlap directly with the loop length. The UI shows the "
                 "resulting effective milliseconds while frozen." };
    case PL_PARAM_FREEZE_AUTO_LEVEL:
        return { "Normalises captured vowels to a consistent synth level.",
                 "The captured loop is brought toward -18 dBFS with a -1 dBFS "
                 "peak safety cap, but silence below -54 dBFS is never boosted. "
                 "Toggling it live smoothly slews the gain over 20 ms." };
    case PL_PARAM_SUSTAIN_MODE:
        return { "Chooses the role of the Sustain Pedal (MIDI CC64).",
                 "Hold Notes keeps the classic sustain behaviour. Freeze uses "
                 "CC64 as a Hold-to-Sample trigger (same 180 ms rule as the UI "
                 "button). In Freeze mode CC64 is consumed and never sticks "
                 "MIDI notes." };
    case PL_PARAM_FREEZE_MIDI_CC:
        return { "Assigns an optional dedicated MIDI CC to Freeze.",
                 "0 is Off. CC 1..119 uses the same Hold-to-Sample gesture as "
                 "the UI button (hold >= 180 ms samples, release commits, "
                 "short tap clears). CC1 (mod wheel), CC64 (sustain) and "
                 "CC120/123 (panic) keep their dedicated roles." };
    case PL_PARAM_ENV_ATTACK_MS:
        return { "Sets the per-voice ADSR attack time for MIDI notes and harmony.",
                 "0 ms keeps the fast anti-click ramp. Longer values swell each "
                 "new MIDI Mono or MIDI Poly note, and each MIDI Chord or Scale "
                 "harmony voice whenever its target note changes. Voices already "
                 "sounding dip softly for 15 ms before the new attack while "
                 "unchanged held or rolled notes stay calm. Default "
                 "0 / 0 / 100 / 20 ms stays bit-identical to the old anti-click "
                 "behaviour; Free, Sidechain and Fixed Stack stay unaffected." };
    case PL_PARAM_ENV_DECAY_MS:
        return { "Sets the per-voice ADSR decay time.",
                 "After the attack the voice glides from full level down to the "
                 "Sustain level over this time. 0 ms disables decay; it shapes "
                 "MIDI Mono/Poly notes and MIDI Chord / Scale harmony voices." };
    case PL_PARAM_ENV_SUSTAIN_PCT:
        return { "Sets the held level of the per-voice ADSR.",
                 "100 % keeps the note at full level. Lower values let the "
                 "attack and decay settle to a quieter sustain, and dragging "
                 "the slider while holding a chord is smoothed over 10 ms so it "
                 "never clicks." };
    case PL_PARAM_ENV_RELEASE_MS:
        return { "Sets the per-voice release time after Note Off.",
                 "The voice fades from its current level to silence over this "
                 "time before returning to idle. 20 ms matches the legacy "
                 "anti-click release; MIDI Chord release follows Env Release "
                 "with Chord Hold = Off. Voice stealing always uses the fast "
                 "20 ms fade." };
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

} // namespace ui_detail
} // namespace pldpf

START_NAMESPACE_DISTRHO
using namespace pldpf;
using namespace pldpf::ui_detail;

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
            PL_PARAM_FORMANT_MIX, PL_PARAM_LPC_ORDER, PL_PARAM_FORMANT_LOOKAHEAD,
            PL_PARAM_BEATBOX_BYPASS
        };
        static const int kHarmonyIds[] = {
            PL_PARAM_HARMONY_KEY, PL_PARAM_HARMONY_SCALE,
            PL_PARAM_HARMONY_VOICING,
            PL_PARAM_HARMONY_CHORD_HOLD,
            PL_PARAM_HARMONY_AVOID_LEAD, PL_PARAM_HARMONY_MOTION,
            PL_PARAM_HARMONY_SLOT_1,
            PL_PARAM_HARMONY_SLOT_2, PL_PARAM_HARMONY_SLOT_3,
            PL_PARAM_HARMONY_SLOT_4, PL_PARAM_HARMONY_SLOT_5,
            PL_PARAM_HARMONY_SLOT_6, PL_PARAM_HARMONY_SLOT_7,
            PL_PARAM_HARMONY_SLOT_8,
            PL_PARAM_HARMONY_SLOT_9, PL_PARAM_HARMONY_SLOT_10,
            PL_PARAM_HARMONY_SLOT_11, PL_PARAM_HARMONY_SLOT_12,
            PL_PARAM_HARMONY_SLOT_13, PL_PARAM_HARMONY_SLOT_14,
            PL_PARAM_HARMONY_SLOT_15, PL_PARAM_HARMONY_SLOT_16
        };
        static const int kHumanizeIds[] = {
            PL_PARAM_HUMANIZE_AMOUNT, PL_PARAM_HUMANIZE_TIMING_MS,
            PL_PARAM_HUMANIZE_DETUNE_CENTS, PL_PARAM_HUMANIZE_SCOOP,
            PL_PARAM_HUMANIZE_DYNAMICS, PL_PARAM_HUMANIZE_FORMANT_SPREAD,
            PL_PARAM_VOICE_CHARACTER, PL_PARAM_HUMANIZE_RETRIGGER_MS
        };
        static const int kVoicesIds[] = {
            PL_PARAM_PITCH_SOURCE, PL_PARAM_PITCH_REFERENCE,
            PL_PARAM_FIXED_REFERENCE_NOTE,
            PL_PARAM_HARMONY_TRACK, PL_PARAM_HARMONY_PULL_SEC,
            PL_PARAM_PITCH_SEMITONES,
            PL_PARAM_GLIDE_MS, PL_PARAM_PORTAMENTO_MODE,
            PL_PARAM_MAX_VOICES, PL_PARAM_VOICE_UNISON, PL_PARAM_VOICE_MIX,
            PL_PARAM_SPREAD, PL_PARAM_DRY_WET,
            PL_PARAM_CHOIR_BASS_DB, PL_PARAM_CHOIR_AIR_DB
        };
        static const int kMidiIds[] = {
            PL_PARAM_PITCH_WHEEL_RANGE, PL_PARAM_VELOCITY_DEPTH,     PL_PARAM_MOD_DEPTH_CENTS,
            PL_PARAM_AFTERTOUCH_MODE,   PL_PARAM_SUSTAIN_MODE,       PL_PARAM_FREEZE_MIDI_CC,
            PL_PARAM_MPE_IN_MODE,       PL_PARAM_MIDI_OUT_ENABLED,   PL_PARAM_MIDI_OUT_MODE,
            PL_PARAM_BEND_RANGE,        PL_PARAM_MPE_OUT_BEND_RANGE, PL_PARAM_VELOCITY_FLOOR,
            PL_PARAM_VELOCITY_CEILING};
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
        static const int kFreezeIds[] = {
            PL_PARAM_FREEZE_ACTIVE, PL_PARAM_FREEZE_MODE,
            PL_PARAM_FREEZE_PITCH_FOLLOW, PL_PARAM_FREEZE_XFADE_PCT,
            PL_PARAM_FREEZE_AUTO_LEVEL, PL_PARAM_SUSTAIN_MODE,
            PL_PARAM_FREEZE_MIDI_CC, PL_PARAM_ENV_ATTACK_MS,
            PL_PARAM_ENV_DECAY_MS, PL_PARAM_ENV_SUSTAIN_PCT,
            PL_PARAM_ENV_RELEASE_MS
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
        else if (helpTab_ == DeckFreeze)
        {
            ids = kFreezeIds;
            count = static_cast<int>(sizeof(kFreezeIds) / sizeof(kFreezeIds[0]));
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
                    commitParamValue(i, static_cast<float>(d->def));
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
                    commitParamValue(i, static_cast<float>(d->def));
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

END_NAMESPACE_DISTRHO
