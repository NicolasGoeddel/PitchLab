/*
 * PitchLab - DPF plugin metadata (Package I, Step 1).
 *
 * Host-neutral core (src/core, src/dsp, src/analysis, src/midi) is pure C11.
 * This file only describes the host-facing shape of the DPF adapter:
 * 2 audio inputs (input_1 = audio, input_2 = reference), 2 outputs,
 * MIDI input + output, latency reporting, key/value state and a resizable
 * OpenGL3 UI.
 */
#ifndef DISTRHO_PLUGIN_INFO_H_INCLUDED
#define DISTRHO_PLUGIN_INFO_H_INCLUDED

#define DISTRHO_PLUGIN_BRAND          "PitchLab"
#define DISTRHO_PLUGIN_NAME           "PitchLab"
#define DISTRHO_PLUGIN_URI            "https://goeddel.net/plugins/pitchlab"
#define DISTRHO_PLUGIN_CLAP_ID        "net.goeddel.pitchlab"
#define DISTRHO_PLUGIN_CLAP_FEATURES  "audio-effect", "pitch-shifter", "utility"

/* 4-character identifiers for VST3/AU. Keep stable once released. */
#define DISTRHO_PLUGIN_BRAND_ID       Plab
#define DISTRHO_PLUGIN_UNIQUE_ID      PitL

#define DISTRHO_PLUGIN_HAS_UI             1
#define DISTRHO_PLUGIN_IS_RT_SAFE         1
#define DISTRHO_PLUGIN_NUM_INPUTS         2
#define DISTRHO_PLUGIN_NUM_OUTPUTS        2
#define DISTRHO_PLUGIN_WANT_MIDI_INPUT    1
#define DISTRHO_PLUGIN_WANT_MIDI_OUTPUT   1
/* WP-87a: advertise both plain MIDI and MPE note dialects to hosts (CLAP
 * preferred dialect = MIDI_MPE; AU kAudioUnitProperty_SupportsMPE = 1). */
#define DISTRHO_PLUGIN_WANT_MIDI_AS_MPE 1
#define DISTRHO_PLUGIN_WANT_LATENCY       1
#define DISTRHO_PLUGIN_WANT_STATE         1
#define DISTRHO_PLUGIN_WANT_FULL_STATE    1

/* Direct access lets the UI read the atomic telemetry snapshot and the
 * analyzer ring without IPC. The UI guards for a null pointer for hosts
 * that run the UI out-of-process (LV2). */
#define DISTRHO_PLUGIN_WANT_DIRECT_ACCESS 1

/* Resizable OpenGL3 UI. 1140 x 800 is the 1x default from the Lab prototype;
 * min size is enforced by PitchLabDpfUI::setGeometryConstraints(760, 640, ...). */
#define DISTRHO_UI_USER_RESIZABLE     1
#define DISTRHO_UI_DEFAULT_WIDTH      1140
#define DISTRHO_UI_DEFAULT_HEIGHT     800

#define DISTRHO_PLUGIN_LV2_CATEGORY   "lv2:PitchPlugin"
#define DISTRHO_PLUGIN_VST3_CATEGORIES "Fx"

#endif /* DISTRHO_PLUGIN_INFO_H_INCLUDED */
