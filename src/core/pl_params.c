/*
 * PitchLab - Parameter-Deskriptor (WP-20).
 *
 * Reines C11 (siehe Schichtregel). Eine statische Tabelle ist die einzige
 * Wahrheit fuer alle 18 Parameter. Reihenfolge, IDs, Labels, Bereiche,
 * Defaults, Schrittweiten, Automatisierbarkeit und Choice-Reihenfolgen sind
 * exakt wie in der bisherigen createParameterLayout() bzw. den Editor-Strings.
 */
#include "pl_params.h"
#include "../dsp/pl_formant_weights.h"   /* Modellnamen (in beiden Builds) */
#include "../dsp/pl_beatbox_weights.h"

#include <string.h>

/* --- Choice-String-Tabellen (Reihenfolge = Choice-Index) ------------------ */
static const char* const kFftSizeChoices[] =
    { "1024", "2048", "4096", "8192" };
static const char* const kOversamplingChoices[] =
    { "4x", "8x" };
static const char* const kPitchSourceChoices[] =
    { "Free", "Sidechain", "MIDI Mono", "MIDI Poly", "Scale", "MIDI Chord",
      "Fixed Stack" };
static const char* const kPitchReferenceChoices[] =
    { "Target Note", "Fixed Root" };
static const char* const kVoiceMixChoices[] =
    { "1/N", "1/sqrt(N)", "Auto AGC" };
/* WP-81a: diatonischer Skalen-Harmonizer. Indizes sind Vertrag. */
static const char* const kHarmonyKeyChoices[] =
    { "C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B" };
static const char* const kHarmonyScaleChoices[] = {
    "Major", "Natural Minor", "Harmonic Minor", "Melodic Minor",
    "Dorian", "Phrygian", "Lydian", "Mixolydian", "Locrian",
    "Major Pentatonic", "Minor Pentatonic", "Blues"
};
static const char* const kHarmonyVoicingChoices[] = {
    /* Indizes 0..9: Bestandsvertrag (WP-81a/81b). 10..15: WP-81c Choir.
     * 16: WP-81d Grosschor. */
    "3rd Above", "3rd Below", "5th / Power", "Octave Bass",
    "3rd + 5th Above", "Triad Close", "Triad + Bass", "Triad Open",
    "4-Part 7th", "Cluster",
    "SATB Choir", "3 Tenors", "3 Altos", "Gospel SATB",
    "Bass + Close", "Custom Choir", "Big Choir (8v)"
};
/* WP-81c: Stimmlage je Custom-Choir-Slot (Reihenfolge = Choice-Index). */
static const char* const kHarmonySlotChoices[] = {
    "Off", "Bass", "Baritone", "Tenor", "Alto", "Soprano",
    "Follow -3rd", "Follow +3rd", "Follow +5th"
};
/* WP-48b: Reihenfolge = Motor-Enum (0 = Vocoder, 1 = PSOLA).
 * Dritter Eintrag (Index 2) = pitch-synchrone FFT-Engine.
 * Vierter Eintrag (Index 3) = WSOLA (Paket D).
 * Fuenfter Eintrag (Index 4) = Multi-Res FFT (Paket F). Die Indizes 0..3
 * bleiben unveraendert, damit alte Presets denselben Motor waehlen. */
static const char* const kEngineMotorChoices[] =
    { "Phase Vocoder", "PSOLA", "Pitch-Sync FFT", "WSOLA", "Multi-Res FFT" };
/* WP-61/Paket H: Formant-Modus (0 = Aus, 1 = Bewahren, 2 = Entfernen).
 * Die fruehere NN-Variante ist das separate Feld `formantModel`. */
static const char* const kFormantModeChoices[] =
    { "Off", "Preserve", "Flatten" };
/* Paket H / WP-103: Formant-Modellwahl. 0 = Classic LPC, 1..PL_FNN_MODEL_COUNT
 * = einkompilierte NN-Modelle, letzter Eintrag (PL_FNN_MODEL_COUNT + 1) =
 * Cepstrum LPC (in beiden Builds identisch -> portable Presets). */
static const char* const kFormantModelChoices[] = {
    "Classic LPC",
#if PL_FNN_MODEL_COUNT > 0
    PL_FNN_NAME_0,
#endif
#if PL_FNN_MODEL_COUNT > 1
    PL_FNN_NAME_1,
#endif
#if PL_FNN_MODEL_COUNT > 2
    PL_FNN_NAME_2,
#endif
#if PL_FNN_MODEL_COUNT > 3
    PL_FNN_NAME_3,
#endif
#if PL_FNN_MODEL_COUNT > 4
    PL_FNN_NAME_4,
#endif
#if PL_FNN_MODEL_COUNT > 5
    PL_FNN_NAME_5,
#endif
#if PL_FNN_MODEL_COUNT > 6
    PL_FNN_NAME_6,
#endif
#if PL_FNN_MODEL_COUNT > 7
    PL_FNN_NAME_7,
#endif
    "Cepstrum LPC",
};
/* Paket M: Aftertouch-Ziel (0 = Aus, 1 = Lautstaerke, 2 = Vibrato). */
static const char* const kAftertouchModeChoices[] =
    { "Off", "Gain", "Vibrato" };
/* WP-95: Detektionsprofil (0 = Vocal, 1 = Bass). Indizes sind Vertrag. */
static const char* const kDetectionProfileChoices[] =
    { "Vocal", "Bass" };
/* WP-97 Option A: umschaltbares Tonhoehen-Erkennungsverfahren
 * (0 = YIN Legacy, 1 = YIN Fast, 2 = MPM). Indizes sind Vertrag. */
static const char* const kPitchDetectorChoices[] =
    { "YIN", "YIN Fast", "MPM" };
/* WP-96b: Detector Sync (0 = Off, 1 = Auto, 2 = Manual). Indizes sind Vertrag. */
static const char* const kDetectorSyncModeChoices[] =
    { "Off", "Auto", "Manual" };
/* WP-100: Voice-Unison-Betriebsarten. Reihenfolge = Choice-Indizes von
 * PL_PARAM_VOICE_UNISON (Vertrag); Default 0 = Off (1x). */
static const char* const kVoiceUnisonChoices[] = {
    "Off (1x)", "2x", "3x", "4x", "Fill"
};
/* WP-114b: Audio-Freeze-Betriebsart, Pitch-Follow und Sustain-Pedal-Rolle.
 * Indizes sind Vertrag; neue Eintraege nur am Ende. */
static const char* const kFreezeModeChoices[] = {
    "Smooth Pad", "Phase Loop", "Ping-Pong"
};
static const char* const kFreezePitchFollowChoices[] = {
    "Frozen", "Live Input"
};
static const char* const kSustainModeChoices[] = {
    "Hold Notes", "Freeze"
};
/* WP-87a: MIDI-Out operating mode (Choice indices are contract). */
static const char* const kMidiOutModeChoices[] = {
    "Pitch Detect", "Voices (MIDI)", "Voices (MPE)"
};
/* WP-87b: Incoming MPE mode choices (indices are contract). */
static const char* const kMpeInModeChoices[] = {"Auto", "MPE 48 st", "MPE 24 st", "MPE 12 st"};
/* Paket F.1c: Multi-Res Hochband-FFT-Auswahl (0 = Auto, 1..3 = fest). */
static const char* const kMultiResShortFftChoices[] =
    { "Auto", "512", "1024", "2048" };
/* Paket G/H: Beatbox-Modus (0 = Aus, 1 = Nativ, 2..M = NN-Modelle). */
static const char* const kBeatboxBypassChoices[] = {
    "Off", "DSP",
#if PL_BBNN_MODEL_COUNT > 0
    PL_BBNN_NAME_0,
#endif
#if PL_BBNN_MODEL_COUNT > 1
    PL_BBNN_NAME_1,
#endif
#if PL_BBNN_MODEL_COUNT > 2
    PL_BBNN_NAME_2,
#endif
#if PL_BBNN_MODEL_COUNT > 3
    PL_BBNN_NAME_3,
#endif
#if PL_BBNN_MODEL_COUNT > 4
    PL_BBNN_NAME_4,
#endif
#if PL_BBNN_MODEL_COUNT > 5
    PL_BBNN_NAME_5,
#endif
#if PL_BBNN_MODEL_COUNT > 6
    PL_BBNN_NAME_6,
#endif
#if PL_BBNN_MODEL_COUNT > 7
    PL_BBNN_NAME_7,
#endif
};

/*
 * Kanonische Parametertabelle.
 * Reihenfolge = Registrierungsreihenfolge in createParameterLayout().
 * Die Designated Initializers binden jede Zeile fest an ihre PL_ParamId;
 * Index und Enum-Wert koennen dadurch nicht auseinanderlaufen. Die Reihenfolge
 * ist der Vertrag fuer State-Mapping und Host-Adapter (nie umsortieren).
 * Bei PL_PARAM_CHOICE/BOOL ist `def` der Index (Choice) bzw. 0/1 (Bool).
 */
static const PL_ParamDesc kParams[] =
    {[PL_PARAM_PITCH_SEMITONES] = {"pitchSemitones", "Pitch Offset", PL_PARAM_FLOAT, -24.0, 24.0,
                                   0.0, 0.01, 1, NULL, 0, "st",
                                   "Semitone offset; applied internally as 2^(st/12).", "Pitch",
                                   PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_FFT_SIZE] = {"fftSize", "FFT Size", PL_PARAM_CHOICE, 0.0, 3.0, 2.0, 1.0, 0,
                            kFftSizeChoices, 4, "",
                            "FFT size (1024..8192); re-init on the message thread.", "Engine",
                            PL_PARAM_STRUCTURAL_YES},
     [PL_PARAM_OVERSAMPLING] = {"oversampling", "Oversampling", PL_PARAM_CHOICE, 0.0, 1.0, 0.0, 1.0,
                                0, kOversamplingChoices, 2, "", "Oversampling factor 4x or 8x.",
                                "Engine", PL_PARAM_STRUCTURAL_YES},
     [PL_PARAM_A4] = {"a4", "Tuning (A4)", PL_PARAM_FLOAT, 400.0, 480.0, 440.0, 0.1, 0, NULL, 0,
                      "Hz", "Concert pitch used by the detector.", "Detection",
                      PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_FIXED_REFERENCE_NOTE] = {"fixedReferenceNote", "Root Note", PL_PARAM_INT, 0.0, 127.0,
                                        69.0, 1.0, 0, NULL, 0, "",
                                        "Reference note of Fixed Root mode (MIDI).", "Detection",
                                        PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_CONFIDENCE_GATE] = {"confidenceGate", "Confidence Gate", PL_PARAM_FLOAT, 0.0, 1.0,
                                   0.7, 0.01, 0, NULL, 0, "", "Detection confidence threshold.",
                                   "Detection", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_PITCH_THRESHOLD] = {"pitchThreshold", "YIN Threshold", PL_PARAM_FLOAT, 0.05, 0.5,
                                   0.15, 0.001, 0, NULL, 0, "",
                                   "CMNDF threshold of the pitch detector.", "Detection",
                                   PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_MIDI_OUT_ENABLED] = {"midiOutEnabled", "MIDI Out", PL_PARAM_BOOL, 0.0, 1.0, 1.0, 1.0,
                                    1, NULL, 0, "", "MIDI out enabled.", "MIDI",
                                    PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_BEND_RANGE] = {"bendRange", "MIDI Out Bend", PL_PARAM_INT, 1.0, 24.0, 2.0, 1.0, 0,
                              NULL, 0, "st", "Pitch-bend range of the MIDI out in semitones.",
                              "MIDI", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_PITCH_SOURCE] = {"pitchSource", "Pitch Mode", PL_PARAM_CHOICE, 0.0, 6.0, 0.0, 1.0, 0,
                                kPitchSourceChoices, 7, "",
                                "Pitch mode: Free / Sidechain / MIDI Mono / MIDI Poly / Scale / "
                                "MIDI Chord / Fixed Stack.",
                                "Pitch", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_PITCH_REFERENCE] =
         {"pitchReference", "MIDI Tracking", PL_PARAM_CHOICE, 0.0, 1.0, 0.0, 1.0,
          0, kPitchReferenceChoices, 2, "",
          "Tracking mode in MIDI Mono/Poly: Target Note follows live pitch "
          "detection (shaped by Pitch Snap & Pitch Pull); Fixed Root shifts "
          "from Root Note without pitch detection.",
          "Pitch", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_GLIDE_MS] = {"glideMs", "Glide", PL_PARAM_FLOAT, 0.0, 3000.0, 80.0, 1.0, 1, NULL, 0,
                            "ms",
                            "Time constant of the pitch glide, 0..3000 ms. 0 ms snaps "
                            "instantaneously in every mode, including Scale and MIDI Chord; "
                            "values above 0 only glide when Portamento is Overlap, Legato or "
                            "Always. It shapes note slides, Harmony moves and Free-mode pitch "
                            "offset moves; in Target Note the live vocal pitch "
                            "tracking locks immediately instead of dragging behind Glide.",
                            "Pitch", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_MAX_VOICES] = {"maxVoices", "Max Voices", PL_PARAM_INT, 1.0, 16.0, 8.0, 1.0, 0, NULL,
                              0, "", "Maximum voice count (1..PL_MAX_VOICES).", "Poly",
                              PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_VOICE_MIX] = {"voiceMix", "Voice Gain", PL_PARAM_CHOICE, 0.0, 2.0, 2.0, 1.0, 0,
                             kVoiceMixChoices, 3, "", "Voice gain normalisation.", "Poly",
                             PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_DRY_WET] = {"dryWet", "Dry/Wet", PL_PARAM_FLOAT, 0.0, 100.0, 100.0, 0.1, 1, NULL, 0,
                           "%", "Dry/wet mix.", "Mix", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_SPREAD] = {"spread", "Stereo Spread", PL_PARAM_FLOAT, 0.0, 100.0, 35.0, 0.1, 1, NULL,
                          0, "%", "Panning spread by pitch.", "Mix", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_VELOCITY_FLOOR] = {"velocityFloor", "Velocity Floor", PL_PARAM_FLOAT, -90.0, -12.0,
                                  -48.0, 0.1, 1, NULL, 0, "dBFS",
                                  "Lower threshold of the velocity curve.", "Velocity",
                                  PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_VELOCITY_CEILING] = {"velocityCeiling", "Velocity Ceiling", PL_PARAM_FLOAT, -30.0,
                                    0.0, -6.0, 0.1, 1, NULL, 0, "dBFS",
                                    "Upper threshold of the velocity curve.", "Velocity",
                                    PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_ENGINE_MOTOR] = {"engineMotor", "Pitch Engine", PL_PARAM_CHOICE, 0.0, 4.0, 1.0, 1.0,
                                0, kEngineMotorChoices, 5, "",
                                "Pitch engine of the poly stage: Phase Vocoder, PSOLA, "
                                "Pitch-Sync FFT, WSOLA or Multi-Res FFT.",
                                "Engine", PL_PARAM_STRUCTURAL_YES},
     /* WP-62: Wirkt nur im PSOLA-Motor mit Formant-Modus PRESERVE. */
     [PL_PARAM_FORMANT_SHIFT] = {"formantShiftRatio", "Formant Lock", PL_PARAM_FLOAT, 0.0, 100.0,
                                 100.0, 1.0, 1, NULL, 0, "%",
                                 "Formant lock: 100 % = envelope stays, 0 % = follows the pitch.",
                                 "Engine", PL_PARAM_STRUCTURAL_NO},
     /* WP-70a: Wirkt nur im PSOLA-Motor mit Formant-Modus PRESERVE. */
     [PL_PARAM_FORMANT_MIX] = {"formantMix", "Formant Depth", PL_PARAM_FLOAT, 0.0, 100.0, 100.0,
                               1.0, 1, NULL, 0, "%", "Formant depth: 100 % = full, 0 % = neutral.",
                               "Engine", PL_PARAM_STRUCTURAL_NO},
     /* WP-62-Rest: Suchbereich der Tonhoehenerkennung. min < max wird im
      * Detektor gegenseitig abgesichert (Klemmen statt undefiniert rechnen). */
     [PL_PARAM_PITCH_MIN_HZ] = {"pitchMinHz", "Pitch Min", PL_PARAM_FLOAT, 20.0, 500.0, 60.0, 1.0,
                                0, NULL, 0, "Hz", "Lower limit of pitch detection.", "Detection",
                                PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_PITCH_MAX_HZ] = {"pitchMaxHz", "Pitch Max", PL_PARAM_FLOAT, 500.0, 4000.0, 1200.0,
                                1.0, 0, NULL, 0, "Hz", "Upper limit of pitch detection.",
                                "Detection", PL_PARAM_STRUCTURAL_NO},
     /* WP-62-Rest: LPC-Ordnung. Rekonfiguration, deshalb nicht automatisierbar. */
     [PL_PARAM_LPC_ORDER] = {"lpcOrder", "LPC Order", PL_PARAM_INT, 4.0, 64.0, 64.0, 1.0, 0, NULL,
                             0, "", "Order of the LPC analysis filter (4..64).", "Engine",
                             PL_PARAM_STRUCTURAL_NO},
     /* WP-62-Rest: Zeitverhalten der F0-Nachfuehrung. 1.0 = bisheriges
      * Verhalten, >1 = traeger, <1 = flinker. */
     [PL_PARAM_TRACKING_RESPONSIVENESS] = {"trackingResponsiveness", "Tracking Smoothing",
                                           PL_PARAM_FLOAT, 0.2, 4.0, 1.0, 0.05, 1, NULL, 0, "x",
                                           "Pitch tracking smoothing: >1 slower, <1 faster.",
                                           "Detection", PL_PARAM_STRUCTURAL_NO},
     /* WP-61: Betriebsart der Formant-Stufe als echter Deskriptor-Parameter
      * (statt des frueheren experimentellen UI-Schalters). Default aus = 0
      * haelt den Pfad bit-identisch (A/B-Null). Im PSOLA-Motor ist "entfernen"
      * technisch nicht moeglich und wird wie "aus" behandelt. */
     [PL_PARAM_FORMANT_MODE] = {"formantMode", "Formant", PL_PARAM_CHOICE, 0.0, 2.0, 1.0, 1.0, 0,
                                kFormantModeChoices, 3, "",
                                "Formant stage: Off / Preserve / Flatten. The model is chosen "
                                "via `formantModel`.",
                                "Engine", PL_PARAM_STRUCTURAL_NO},
     /* Pitch-synchrone FFT: Obergrenze der Fensterlaenge in Millisekunden.
      * Konfigurationszeit (Latenz haengt davon ab), daher nicht automatisierbar.
      * Default 40 ms: deckt im Analysefenster rund 3 Perioden bis ~75 Hz ab
      * (bassfest genug fuer C3) und bleibt mit ~63 ms unter der Latenz des
      * bisherigen Vocoders (128 + 4096). */
     [PL_PARAM_PSYNC_WINDOW_MS] = {"psyncWindowMs", "Pitch-Sync Window", PL_PARAM_FLOAT, 5.0, 200.0,
                                   40.0, 1.0, 0, NULL, 0, "ms",
                                   "Upper limit of the Pitch-Sync FFT window; it also fixes the "
                                   "constant latency.",
                                   "Engine", PL_PARAM_STRUCTURAL_YES},
     /* Paket M: MIDI-Expressivitaet (unabhaengig vom MIDI-Out-Bend). */
     [PL_PARAM_PITCH_WHEEL_RANGE] =
         {"pitchWheelRange", "Pitch Wheel Range", PL_PARAM_INT, 0.0, 24.0, 2.0, 1.0, 0, NULL, 0,
          "st", "Incoming MIDI pitch-wheel range in semitones (0 = off, 1..24 = +/-N st).", "MIDI",
          PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_VELOCITY_DEPTH] =
         {"velocityDepth", "Velocity Depth", PL_PARAM_FLOAT, 0.0, 100.0, 0.0, 1.0, 1, NULL, 0, "%",
          "Per-voice velocity-to-loudness depth (0 % = off, 100 % = full dynamics).", "MIDI",
          PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_MOD_DEPTH_CENTS] =
         {"modDepthCents", "Mod Depth", PL_PARAM_FLOAT, 0.0, 200.0, 50.0, 1.0, 1, NULL, 0, "ct",
          "Maximum vibrato depth from mod wheel (CC1) and aftertouch in cents.", "MIDI",
          PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_AFTERTOUCH_MODE] =
         {"aftertouchMode", "Aftertouch", PL_PARAM_CHOICE, 0.0, 2.0, 0.0, 1.0, 0,
          kAftertouchModeChoices, 3, "",
          "Aftertouch target (channel pressure / poly aftertouch): Off / Gain / Vibrato.", "MIDI",
          PL_PARAM_STRUCTURAL_NO},
     /* Paket F.1c: Multi-Res FFT Konfiguration (Hochband-FFT + Split-Hz). */
     [PL_PARAM_MULTIRES_SHORT_FFT] = {"multiResShortFft", "High-Band FFT", PL_PARAM_CHOICE, 0.0,
                                      3.0, 0.0, 1.0, 0, kMultiResShortFftChoices, 4, "",
                                      "High-band FFT size of the Multi-Res engine: Auto (1024 <= "
                                      "50 kHz, 2048 > 50 kHz) or fixed 512/1024/2048 (< FFT size).",
                                      "Engine", PL_PARAM_STRUCTURAL_YES},
     [PL_PARAM_MULTIRES_SPLIT_HZ] = {"multiResSplitHz", "Band Split", PL_PARAM_FLOAT, 400.0, 4000.0,
                                     1400.0, 10.0, 1, NULL, 0, "Hz",
                                     "Crossover frequency between low and high band in the "
                                     "Multi-Res engine (400..4000 Hz, live).",
                                     "Engine", PL_PARAM_STRUCTURAL_NO},
     /* Paket G/H: Beatbox-Trennung vor den Stimmen. */
     [PL_PARAM_BEATBOX_BYPASS] = {"beatboxBypass", "Beatbox Bypass", PL_PARAM_CHOICE, 0.0,
                                  (double)(1 + PL_BBNN_MODEL_COUNT), 0.0, 1.0, 0,
                                  kBeatboxBypassChoices, 2 + PL_BBNN_MODEL_COUNT, "",
                                  "Realtime beatbox/vocal separation: Off / DSP / NN model. "
                                  "Kicks, snares and hi-hats pass through unpitched at +0 dB "
                                  "(+21 ms latency when on).",
                                  "Engine", PL_PARAM_STRUCTURAL_YES},
     /* Paket H / WP-103: Formant-Modellwahl; 0 = Classic LPC,
      * 1..PL_FNN_MODEL_COUNT = NN-Modelle, PL_FNN_MODEL_COUNT + 1 = Cepstrum LPC. */
     [PL_PARAM_FORMANT_MODEL] =
         {"formantModel", "Formant Model", PL_PARAM_CHOICE, 0.0, (double)(PL_FNN_MODEL_COUNT + 1),
          (double)(PL_FNN_MODEL_COUNT + 1), 1.0, 0, kFormantModelChoices, 2 + PL_FNN_MODEL_COUNT,
          "",
          "Formant model: Classic LPC, a compiled NN model, or Cepstrum LPC "
          "(smooth Phase-Vocoder-like log envelope with tight bass). "
          "Active when `formantMode == Preserve`; switched live without rebuild.",
          "Formant", PL_PARAM_STRUCTURAL_NO},
     /* WP-81a: diatonischer Skalen-Harmonizer. Vier Choice-Parameter,
      * ausschliesslich am Ende; Defaults halten alle Altmodi bit-identisch. */
     [PL_PARAM_HARMONY_KEY] = {"harmonyKey", "Key", PL_PARAM_CHOICE, 0.0, 11.0, 0.0, 1.0, 1,
                               kHarmonyKeyChoices, 12, "",
                               "Root key of the diatonic Scale pitch mode (C..B).", "Harmony",
                               PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SCALE] = {"harmonyScale", "Scale", PL_PARAM_CHOICE, 0.0, 11.0, 0.0, 1.0, 1,
                                 kHarmonyScaleChoices, 12, "",
                                 "Scale used to snap and stack harmony voices in Scale pitch mode.",
                                 "Harmony", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_VOICING] = {"harmonyVoicing", "Voicing", PL_PARAM_CHOICE, 0.0, 16.0, 5.0,
                                   1.0, 1, kHarmonyVoicingChoices, 17, "",
                                   "Fixed voice-role layout added above and below the sung note. "
                                   "The choir presets use fixed vocal registers; Big Choir (8v) "
                                   "doubles bass, tenor, alto and soprano for a lush ensemble.",
                                   "Harmony", PL_PARAM_STRUCTURAL_NO},
     /* WP-81c: stufenloser Snap 0..100 %; 100 % = exakt gleichtemperiert,
      * 0 % = volles Follow Vibrato. Der fruehere Choice-Index 1 (Snap) ist
      * als 100 % nahtlos abgebildet. */
     [PL_PARAM_HARMONY_TRACK] = {"harmonyTrack", "Pitch Snap", PL_PARAM_FLOAT, 0.0, 100.0, 100.0,
                                 1.0, 1, NULL, 0, "%",
                                 "Continuous pitch snap across Scale, MIDI Chord, and MIDI "
                                 "Mono/Poly (Target Note): 0 % follows the singer's vibrato and "
                                 "scoops with chromatic/scale hysteresis, 100 % locks every voice "
                                 "to equal temperament.",
                                 "Pitch", PL_PARAM_STRUCTURAL_NO},
     /* WP-81b: haelt den erkannten MIDI-Akkord nach dem Loslassen aller Tasten. */
     [PL_PARAM_HARMONY_CHORD_HOLD] =
         {"harmonyChordHold", "Chord Hold", PL_PARAM_BOOL, 0.0, 1.0, 1.0, 1.0, 1, NULL, 0, "",
          "Keeps the detected MIDI chord alive after the keys are released "
          "until the next chord starts (MIDI Chord pitch mode).",
          "Harmony", PL_PARAM_STRUCTURAL_NO},
     /* WP-81c: langsame Intonations-Schwerkraft (0 = Off). */
     [PL_PARAM_HARMONY_PULL_SEC] =
         {"harmonyPullSec", "Pitch Pull", PL_PARAM_FLOAT, 0.0, 4.0, 0.0, 0.05, 1, NULL, 0, "s",
          "Slow pitch gravity across Scale, MIDI Chord, and MIDI Mono/Poly "
          "(Target Note): 0 = off; 0.2..4 s is the pull time constant. Fast "
          "vibrato passes while steady intonation drifts back to pitch.",
          "Pitch", PL_PARAM_STRUCTURAL_NO},
     /* WP-81c: keine Harmoniestimme auf der gesungenen Lead-Note. */
     [PL_PARAM_HARMONY_AVOID_LEAD] =
         {"harmonyAvoidLead", "Avoid Lead", PL_PARAM_BOOL, 0.0, 1.0, 0.0, 1.0, 1, NULL, 0, "",
          "Keeps every harmony voice off the sung lead note, so the choir "
          "stays distinct from the melody.",
          "Harmony", PL_PARAM_STRUCTURAL_NO},
     /* WP-81c: vier frei belegbare Custom-Choir-Stimmen. */
     [PL_PARAM_HARMONY_SLOT_1] = {"harmonySlot1", "Voice 1", PL_PARAM_CHOICE, 0.0, 8.0, 1.0, 1.0, 1,
                                  kHarmonySlotChoices, 9, "",
                                  "Voice slot 1 of Custom Choir (default Bass).", "Harmony",
                                  PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_2] = {"harmonySlot2", "Voice 2", PL_PARAM_CHOICE, 0.0, 8.0, 3.0, 1.0, 1,
                                  kHarmonySlotChoices, 9, "",
                                  "Voice slot 2 of Custom Choir (default Tenor).", "Harmony",
                                  PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_3] = {"harmonySlot3", "Voice 3", PL_PARAM_CHOICE, 0.0, 8.0, 4.0, 1.0, 1,
                                  kHarmonySlotChoices, 9, "",
                                  "Voice slot 3 of Custom Choir (default Alto).", "Harmony",
                                  PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_4] = {"harmonySlot4", "Voice 4", PL_PARAM_CHOICE, 0.0, 8.0, 5.0, 1.0, 1,
                                  kHarmonySlotChoices, 9, "",
                                  "Voice slot 4 of Custom Choir (default Soprano).", "Harmony",
                                  PL_PARAM_STRUCTURAL_NO},
     /* WP-81d: vier weitere Custom-Choir-Slots, Default Off. */
     [PL_PARAM_HARMONY_SLOT_5] = {"harmonySlot5", "Voice 5", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0, 1,
                                  kHarmonySlotChoices, 9, "",
                                  "Voice slot 5 of Custom Choir (default Off).", "Harmony",
                                  PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_6] = {"harmonySlot6", "Voice 6", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0, 1,
                                  kHarmonySlotChoices, 9, "",
                                  "Voice slot 6 of Custom Choir (default Off).", "Harmony",
                                  PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_7] = {"harmonySlot7", "Voice 7", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0, 1,
                                  kHarmonySlotChoices, 9, "",
                                  "Voice slot 7 of Custom Choir (default Off).", "Harmony",
                                  PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_8] = {"harmonySlot8", "Voice 8", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0, 1,
                                  kHarmonySlotChoices, 9, "",
                                  "Voice slot 8 of Custom Choir (default Off).", "Harmony",
                                  PL_PARAM_STRUCTURAL_NO},
     /* WP-81e: blendet zwischen ruhigem Pad und mitwandernden Oberstimmen;
      * der Bass bleibt immer in G1..D3 verankert. */
     [PL_PARAM_HARMONY_MOTION] = {"harmonyMotion", "Choir Motion", PL_PARAM_FLOAT, 0.0, 100.0, 50.0,
                                  1.0, 1, NULL, 0, "%",
                                  "Blends between a calm pad (0 %) and upper choir voices that "
                                  "follow the melody (100 %). The bass stays anchored in G1-D3.",
                                  "Harmony", PL_PARAM_STRUCTURAL_NO},
     /* WP-82: Voice-Humanizing. Ausschliesslich am Ende angehaengt (gesamt 56);
      * Default 0 % haelt den Audio-Pfad bit-identisch (A/B-Null). */
     [PL_PARAM_HUMANIZE_AMOUNT] = {"humanizeAmount", "Humanize", PL_PARAM_FLOAT, 0.0, 100.0, 0.0,
                                   1.0, 1, NULL, 0, "%",
                                   "Master depth of the voice humanizer: 0 % is a bit-identical "
                                   "bypass; higher values add micro-timing, drift, onset scoop and "
                                   "voice dynamics.",
                                   "Humanize", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HUMANIZE_TIMING_MS] =
         {"humanizeTimingMs", "Timing Spread", PL_PARAM_FLOAT, 0.0, 30.0, 12.0, 0.5, 1, NULL, 0,
          "ms",
          "Maximum per-voice micro-timing lag (0..30 ms). Voice 0 stays "
          "tighter so the bass anchors the chord.",
          "Humanize", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HUMANIZE_DETUNE_CENTS] =
         {"humanizeDetuneCents", "Pitch Drift", PL_PARAM_FLOAT, 0.0, 30.0, 10.0, 0.5, 1, NULL, 0,
          "ct",
          "Scale of the organic static intonation offset plus slow 1/f "
          "vocal drift per voice (0..30 cents).",
          "Humanize", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HUMANIZE_SCOOP] = {"humanizeScoop", "Onset Scoop", PL_PARAM_FLOAT, 0.0, 100.0, 35.0,
                                  1.0, 1, NULL, 0, "%",
                                  "Depth of the natural vocal onset scoop from below the target "
                                  "pitch, with a subtle overshoot before settling (0..100 %).",
                                  "Humanize", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HUMANIZE_DYNAMICS] = {"humanizeDynamics", "Voice Dynamics", PL_PARAM_FLOAT, 0.0,
                                     100.0, 30.0, 1.0, 1, NULL, 0, "%",
                                     "Subtle per-voice level variation (up to +/-1.5 dB) so chords "
                                     "breathe instead of staying perfectly static (0..100 %).",
                                     "Humanize", PL_PARAM_STRUCTURAL_NO},
     /* WP-98/WP-99c: Per-Stimme-Formantspreizung (0..50 %). Ausschliesslich
      * am Ende (gesamt 71); Default 0 % ist ein bit-identischer Bypass. */
     [PL_PARAM_HUMANIZE_FORMANT_SPREAD] =
         {"humanizeFormantSpread", "Formant Spread", PL_PARAM_FLOAT, 0.0, 50.0, 0.0, 0.5, 1, NULL,
          0, "%",
          "Per-voice formant spread in percent (0..50 %, 0 = off; musically "
          "symmetric scaling, active when Formant Mode is Preserve).",
          "Humanize", PL_PARAM_STRUCTURAL_NO},
     /* WP-99: Fixed Stack (Pitch Mode 6). Acht feste Halbton-Offsets und der
      * Fill-Schalter; ausschliesslich am Ende angehaengt (gesamt 80). Defaults
      * halten alle bestehenden Audio-Referenzdateien bit-identisch. */
     [PL_PARAM_STACK_SLOT_1] = {"stackSlot1", "Stack 1", PL_PARAM_INT, -25.0, 24.0, 0.0, 1.0, 1,
                                NULL, 0, "st",
                                "Fixed Stack voice 1 semitone offset (-25 = Off, -24..+24 st; "
                                "default 0 st).",
                                "Harmony", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_STACK_SLOT_2] = {"stackSlot2", "Stack 2", PL_PARAM_INT, -25.0, 24.0, -25.0, 1.0, 1,
                                NULL, 0, "st",
                                "Fixed Stack voice 2 semitone offset (-25 = Off, -24..+24 st; "
                                "default Off).",
                                "Harmony", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_STACK_SLOT_3] = {"stackSlot3", "Stack 3", PL_PARAM_INT, -25.0, 24.0, -25.0, 1.0, 1,
                                NULL, 0, "st",
                                "Fixed Stack voice 3 semitone offset (-25 = Off, -24..+24 st; "
                                "default Off).",
                                "Harmony", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_STACK_SLOT_4] = {"stackSlot4", "Stack 4", PL_PARAM_INT, -25.0, 24.0, -25.0, 1.0, 1,
                                NULL, 0, "st",
                                "Fixed Stack voice 4 semitone offset (-25 = Off, -24..+24 st; "
                                "default Off).",
                                "Harmony", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_STACK_SLOT_5] = {"stackSlot5", "Stack 5", PL_PARAM_INT, -25.0, 24.0, -25.0, 1.0, 1,
                                NULL, 0, "st",
                                "Fixed Stack voice 5 semitone offset (-25 = Off, -24..+24 st; "
                                "default Off).",
                                "Harmony", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_STACK_SLOT_6] = {"stackSlot6", "Stack 6", PL_PARAM_INT, -25.0, 24.0, -25.0, 1.0, 1,
                                NULL, 0, "st",
                                "Fixed Stack voice 6 semitone offset (-25 = Off, -24..+24 st; "
                                "default Off).",
                                "Harmony", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_STACK_SLOT_7] = {"stackSlot7", "Stack 7", PL_PARAM_INT, -25.0, 24.0, -25.0, 1.0, 1,
                                NULL, 0, "st",
                                "Fixed Stack voice 7 semitone offset (-25 = Off, -24..+24 st; "
                                "default Off).",
                                "Harmony", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_STACK_SLOT_8] = {"stackSlot8", "Stack 8", PL_PARAM_INT, -25.0, 24.0, -25.0, 1.0, 1,
                                NULL, 0, "st",
                                "Fixed Stack voice 8 semitone offset (-25 = Off, -24..+24 st; "
                                "default Off).",
                                "Harmony", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_STACK_FILL] = {"stackFill", "Fill to Max Voices", PL_PARAM_BOOL, 0.0, 1.0, 1.0, 1.0,
                              1, NULL, 0, "",
                              "Repeats active Fixed Stack slots round-robin up to Max Voices "
                              "(1..16) for unison chorus or doubled stacks.",
                              "Harmony", PL_PARAM_STRUCTURAL_NO},
     /* WP-99c: universeller Attack-Retrigger (0 = Off, 5..200 ms) fuer alle
      * Pitch-Modi; 0 ms haelt den Audio-Pfad bit-identisch. */
     [PL_PARAM_HUMANIZE_RETRIGGER_MS] =
         {"humanizeRetriggerMs", "Attack Retrigger", PL_PARAM_FLOAT, 0.0, 200.0, 0.0, 5.0, 1, NULL,
          0, "ms",
          "Minimum unvoiced pause before a new voiced attack re-triggers "
          "Humanize (0 = Off, 5..200 ms; works in all pitch modes at 0 ms "
          "extra latency).",
          "Humanize", PL_PARAM_STRUCTURAL_NO},
     /* WP-92: Choir Tone auf dem Wet-Bus (nur Wet, 0 Samples Extra-Latenz,
      * Default 0 dB = bit-identischer Bypass). */
     [PL_PARAM_CHOIR_BASS_DB] = {"choirBassDb", "Choir Bass", PL_PARAM_FLOAT, -12.0, 12.0, 0.0, 0.1,
                                 1, NULL, 0, "dB",
                                 "Low-shelf at 150 Hz on the wet choir bus only; the dry lead "
                                 "stays untouched, 0 dB is an exact bypass and it adds zero "
                                 "latency. Boost it for fuller low Phase-Vocoder voices, cut it to "
                                 "remove mud from dense chords.",
                                 "Mix", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_CHOIR_AIR_DB] = {"choirAirDb", "Choir Air", PL_PARAM_FLOAT, -12.0, 12.0, 0.0, 0.1, 1,
                                NULL, 0, "dB",
                                "High-shelf at 3.5 kHz on the wet choir bus only; the dry lead "
                                "stays untouched, 0 dB is an exact bypass and it adds zero "
                                "latency. A gentle cut tucks WSOLA/PSOLA harmonies softly behind "
                                "the dry lead, a boost adds shimmer to the top.",
                                "Mix", PL_PARAM_STRUCTURAL_NO},
     /* WP-92 / WP-100c: Portamento fuer MIDI Mono/Poly/Scale/Chord.
      * Continuously variable integer slider -1..501. Default Off (-1) haelt
      * die Audio-Referenzdateien bit-identisch. */
     [PL_PARAM_PORTAMENTO_MODE] =
         {"portamentoMode", "Portamento", PL_PARAM_INT, -1.0, 501.0, -1.0, 1.0, 0, NULL, 0, "ms",
          "Portamento gap tolerance across MIDI Mono, MIDI Poly, Scale and "
          "MIDI Chord: -1 = Off (always snap), 0 = Overlap (0 ms gap, "
          "overlapping keys only), 1..500 ms = Legato gap/pause window, "
          "501 = Always (glide after any pause).",
          "Pitch", PL_PARAM_STRUCTURAL_NO},
     /* WP-95: Quellprofil des Detektors und Eingangs-Pegelgate. Beide
      * ausschliesslich am Ende angehaengt; Default Vocal + -66 dBFS haelt die
      * Audio-Referenzdateien bit-identisch. */
     [PL_PARAM_DETECTION_PROFILE] = {"detectionProfile", "Detection Profile", PL_PARAM_CHOICE, 0.0,
                                     1.0, 0.0, 1.0, 0, kDetectionProfileChoices, 2, "",
                                     "Pitch detector profile: Vocal (with vocal-fry guard) or Bass "
                                     "(low-latency pluck & damping guard).",
                                     "Detection", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_LEVEL_GATE_DB] = {"levelGateDb", "Level Gate", PL_PARAM_FLOAT, -66.0, -20.0, -66.0,
                                 0.5, 1, NULL, 0, "dBFS",
                                 "Minimum input level for pitch detection (-66 dBFS = legacy "
                                 "default).",
                                 "Detection", PL_PARAM_STRUCTURAL_NO},
     /* WP-96: Detector Sync (Ziel-Latenz-Lookahead, nicht automatisierbar) und
      * Wet Attack Swell (0 Samples Extra-Latenz). Ausschliesslich am Ende. */
     [PL_PARAM_DETECTOR_SYNC_MS] =
         {"detectorSyncMs", "Sync Target", PL_PARAM_FLOAT, 0.0, 80.0, 54.0, 1.0, 0, NULL, 0, "ms",
          "Manual target latency for detector-to-engine sync lookahead "
          "(only when Detector Sync = Manual). Adds delay only when motor "
          "latency is lower.",
          "Detection", PL_PARAM_STRUCTURAL_CONDITIONAL},
     [PL_PARAM_WET_ATTACK_SWELL_MS] =
         {"wetAttackSwellMs", "Wet Attack Swell", PL_PARAM_FLOAT, 0.0, 60.0, 0.0, 1.0, 1, NULL, 0,
          "ms",
          "Soft wet-only swell after pitch-detector attack transitions "
          "(0 ms = Off, 0 samples extra latency).",
          "Detection", PL_PARAM_STRUCTURAL_NO},
     /* WP-96b: Betriebsart des Detector Sync. Auto leitet das Ziel aus Profil und
      * Pitch Min ab und deaktiviert sich in Free / Fixed Root; Manual nutzt den
      * Sync Target-Regler. Nicht automatisierbar (Latenz/Rebuild). */
     [PL_PARAM_DETECTOR_SYNC_MODE] =
         {"detectorSyncMode", "Detector Sync", PL_PARAM_CHOICE, 0.0, 2.0, 0.0, 1.0, 0,
          kDetectorSyncModeChoices, 3, "",
          "Off disables the lookahead. Auto derives the target from Detection "
          "Profile and Pitch Min and stays at 0 ms in Free or Fixed Root. "
          "Manual uses the Sync Target slider.",
          "Detection", PL_PARAM_STRUCTURAL_YES},
     /* WP-97: Umschaltbare Tonhoehen-Erkennung und getrennte Input-1-/Input-2-
      * (Sidechain-)Konfiguration. Ausschliesslich am Ende (gesamt 70). */
     [PL_PARAM_PITCH_DETECTOR] = {"pitchDetector", "Pitch Detector", PL_PARAM_CHOICE, 0.0, 2.0, 1.0,
                                  1.0, 0, kPitchDetectorChoices, 3, "",
                                  "Pitch detection algorithm for Input 1 (Main): YIN (legacy, "
                                  "bit-identical), YIN Fast (backward-anchored, low bass latency) "
                                  "or MPM (McLeod, one FFT per window, fastest lock).",
                                  "Detection", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_REF_PITCH_DETECTOR] = {"refPitchDetector", "Sidechain Detector", PL_PARAM_CHOICE,
                                      0.0, 2.0, 0.0, 1.0, 0, kPitchDetectorChoices, 3, "",
                                      "Pitch detection algorithm for Input 2 (Sidechain): YIN, "
                                      "YIN Fast or MPM.",
                                      "Detection", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_REF_DETECTION_PROFILE] =
         {"refDetectionProfile", "Sidechain Profile", PL_PARAM_CHOICE, 0.0, 1.0, 0.0, 1.0, 0,
          kDetectionProfileChoices, 2, "",
          "Detection profile of Input 2 (Sidechain): Vocal or Bass. Only "
          "active in Sidechain pitch mode.",
          "Detection", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_REF_PITCH_MIN_HZ] = {"refPitchMinHz", "Sidechain Pitch Min", PL_PARAM_FLOAT, 20.0,
                                    500.0, 25.0, 1.0, 0, NULL, 0, "Hz",
                                    "Lower pitch limit of Input 2 (Sidechain) detection.",
                                    "Detection", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_REF_PITCH_MAX_HZ] = {"refPitchMaxHz", "Sidechain Pitch Max", PL_PARAM_FLOAT, 500.0,
                                    4000.0, 1200.0, 1.0, 0, NULL, 0, "Hz",
                                    "Upper pitch limit of Input 2 (Sidechain) detection.",
                                    "Detection", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_REF_LEVEL_GATE_DB] = {"refLevelGateDb", "Sidechain Level Gate", PL_PARAM_FLOAT,
                                     -66.0, -20.0, -66.0, 0.5, 1, NULL, 0, "dBFS",
                                     "Minimum input level for Input 2 (Sidechain) pitch detection.",
                                     "Detection", PL_PARAM_STRUCTURAL_NO},
     /* WP-100: Voice Unison / adaptive Voice-Fill. Ausschliesslich am Ende
      * angehaengt (gesamt 82); Default 0 = Off (1x) ist ein bit-identischer
      * Bypass. */
     [PL_PARAM_VOICE_UNISON] = {"voiceUnison", "Voice Unison", PL_PARAM_CHOICE, 0.0, 4.0, 0.0, 1.0,
                                1, kVoiceUnisonChoices, 5, "",
                                "Doubles active notes or harmony voices up to Max Voices in MIDI "
                                "Poly, MIDI Mono, Scale and MIDI Chord (Off 1x, fixed 2x/3x/4x, or "
                                "adaptive Fill with clone-first stealing; 0 ms extra latency).",
                                "Mix", PL_PARAM_STRUCTURAL_NO},
     /* WP-110: Voice Character (Residual-Timbre-Shaping), ausschliesslich am
      * Ende (gesamt 83); Default 0 % = bit-identischer Bypass. */
     [PL_PARAM_VOICE_CHARACTER] =
         {"voiceCharacter", "Voice Character", PL_PARAM_FLOAT, 0.0, 100.0, 0.0, 1.0, 1, NULL, 0,
          "%",
          "Per-voice residual timbre in the Humanizer (coupled to Humanize "
          "Amount; 0 % = bit-identical bypass): randomized singer variance "
          "(great for Unison & Fixed Stack) plus register bias (firmer gritty "
          "basses, softer airy sopranos). Active in Formant Preserve & Flat "
          "across all 5 engines, 0 ms latency.",
          "Humanize", PL_PARAM_STRUCTURAL_NO},
     /* WP-111: optionaler zentrierter Whitening-Lookahead (+6,7 ms @ 48 kHz)
      * fuer die vier LPC-Motoren. Default 0 (Aus) haelt Latenz und Referenzen
      * bit-identisch. Nicht automatisierbar (Latenzwechsel via Poly-Swap). */
     [PL_PARAM_FORMANT_LOOKAHEAD] =
         {"formantLookahead", "Formant Lookahead", PL_PARAM_BOOL, 0.0, 1.0, 0.0, 1.0, 0, NULL, 0,
          "",
          "Centers LPC formant analysis on the audio (+6.7 ms latency on "
          "WSOLA/PSOLA/Pitch-Sync/Multi-Res; 0 ms on Phase Vocoder) for "
          "zero-lag speech formant preservation. Off = 0 ms extra latency.",
          "Formant", PL_PARAM_STRUCTURAL_YES},
     /* WP-114b: Audio Freeze / Playable Vocal Synth & Voice ADSR.
      * Ausschliesslich am Ende angehaengt (gesamt 95); Defaults halten den
      * Audiosignalweg 100 % bit-identisch und die Latenz bei 0 ms extra. */
     [PL_PARAM_FREEZE_ACTIVE] = {"freezeActive", "Freeze", PL_PARAM_BOOL, 0.0, 1.0, 0.0, 1.0, 1,
                                 NULL, 0, "",
                                 "Hold-to-Sample trigger: hold >= 180 ms samples and commits the "
                                 "captured loop on release; a short tap clears a frozen loop or "
                                 "does nothing while live. Off = bit-identical bypass, 0 ms extra "
                                 "latency.",
                                 "Freeze", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_FREEZE_MODE] = {"freezeMode", "Freeze Mode", PL_PARAM_CHOICE, 0.0, 2.0, 0.0, 1.0, 0,
                               kFreezeModeChoices, 3, "",
                               "Loop mode: Smooth Pad (wandering phase-aligned Hann grains), "
                               "Phase Loop (center-aligned forward loop) or Ping-Pong "
                               "(center-aligned forward/reverse loop). Switched live without "
                               "rebuild or extra latency.",
                               "Freeze", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_FREEZE_PITCH_FOLLOW] =
         {"freezePitchFollow", "Pitch Follow", PL_PARAM_CHOICE, 0.0, 1.0, 0.0, 1.0, 0,
          kFreezePitchFollowChoices, 2, "",
          "Pitch tracking while frozen: Frozen keeps the captured loop "
          "vowel fixed; Live Input feeds the live microphone to the "
          "detector and transposes the frozen vowel to your live melody.",
          "Freeze", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_FREEZE_XFADE_PCT] = {"freezeXfadePct", "Loop Crossfade", PL_PARAM_FLOAT, 2.0, 50.0,
                                    30.0, 1.0, 1, NULL, 0, "%",
                                    "Loop crossfade width in percent of the captured loop "
                                    "(2..50 %, default 30 %); maps to an effective millisecond "
                                    "window per mode shown live in the UI.",
                                    "Freeze", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_FREEZE_AUTO_LEVEL] =
         {"freezeAutoLevel", "Auto Level", PL_PARAM_BOOL, 0.0, 1.0, 1.0, 1.0, 1, NULL, 0, "",
          "Normalises the captured vowel/loop to -18 dBFS with a -1 dBFS "
          "peak safety cap (does not boost silence below -54 dBFS).",
          "Freeze", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_SUSTAIN_MODE] = {"sustainMode", "Sustain Pedal (CC64)", PL_PARAM_CHOICE, 0.0, 1.0,
                                0.0, 1.0, 0, kSustainModeChoices, 2, "",
                                "Role of MIDI CC64: Hold Notes (classic sustain) or Freeze "
                                "(hold-to-sample; CC64 is consumed and never sustains MIDI "
                                "notes).",
                                "MIDI", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_FREEZE_MIDI_CC] = {"freezeMidiCc", "Freeze MIDI CC", PL_PARAM_INT, 0.0, 119.0, 0.0,
                                  1.0, 0, NULL, 0, "",
                                  "Optional dedicated MIDI CC (1..119, 0 = Off) using the same "
                                  "hold-to-sample trigger logic. CC1 (mod wheel), CC64 and "
                                  "CC120/123 keep their dedicated roles.",
                                  "MIDI", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_ENV_ATTACK_MS] = {"envAttackMs", "Env Attack", PL_PARAM_FLOAT, 0.0, 2000.0, 0.0, 1.0,
                                 1, NULL, 0, "ms",
                                 "Per-voice ADSR attack for MIDI notes (0 = fast anti-click "
                                 "ramp). Shapes MIDI Mono/Poly; Free/Scale/Chord/Fixed Stack "
                                 "held voices stay unaffected.",
                                 "Freeze", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_ENV_DECAY_MS] = {"envDecayMs", "Env Decay", PL_PARAM_FLOAT, 0.0, 2000.0, 0.0, 1.0, 1,
                                NULL, 0, "ms",
                                "Per-voice ADSR decay time from 1.0 down to Sustain (0 = off). "
                                "Shapes MIDI notes only.",
                                "Freeze", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_ENV_SUSTAIN_PCT] = {"envSustainPct", "Env Sustain", PL_PARAM_FLOAT, 0.0, 100.0,
                                   100.0, 1.0, 1, NULL, 0, "%",
                                   "Per-voice ADSR sustain level (0..100 %; 100 % = full level). "
                                   "Shapes MIDI notes only.",
                                   "Freeze", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_ENV_RELEASE_MS] = {"envReleaseMs", "Env Release", PL_PARAM_FLOAT, 20.0, 4000.0, 20.0,
                                  1.0, 1, NULL, 0, "ms",
                                  "Per-voice ADSR release time (20..4000 ms). Default 20 ms "
                                  "matches the legacy anti-click release.",
                                  "Freeze", PL_PARAM_STRUCTURAL_NO},
     /* WP-116: acht weitere Custom-Choir-Slots (gesamt 16, 103 Parameter).
      * Ausschliesslich am Ende angehaengt; Default Off haelt alle Referenzen
      * und Presets bit-identisch. */
     [PL_PARAM_HARMONY_SLOT_9] = {"harmonySlot9", "Voice 9", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0, 1,
                                  kHarmonySlotChoices, 9, "",
                                  "Voice slot 9 of Custom Choir (default Off).", "Harmony",
                                  PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_10] = {"harmonySlot10", "Voice 10", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0,
                                   1, kHarmonySlotChoices, 9, "",
                                   "Voice slot 10 of Custom Choir (default Off).", "Harmony",
                                   PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_11] = {"harmonySlot11", "Voice 11", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0,
                                   1, kHarmonySlotChoices, 9, "",
                                   "Voice slot 11 of Custom Choir (default Off).", "Harmony",
                                   PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_12] = {"harmonySlot12", "Voice 12", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0,
                                   1, kHarmonySlotChoices, 9, "",
                                   "Voice slot 12 of Custom Choir (default Off).", "Harmony",
                                   PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_13] = {"harmonySlot13", "Voice 13", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0,
                                   1, kHarmonySlotChoices, 9, "",
                                   "Voice slot 13 of Custom Choir (default Off).", "Harmony",
                                   PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_14] = {"harmonySlot14", "Voice 14", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0,
                                   1, kHarmonySlotChoices, 9, "",
                                   "Voice slot 14 of Custom Choir (default Off).", "Harmony",
                                   PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_15] = {"harmonySlot15", "Voice 15", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0,
                                   1, kHarmonySlotChoices, 9, "",
                                   "Voice slot 15 of Custom Choir (default Off).", "Harmony",
                                   PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_HARMONY_SLOT_16] = {"harmonySlot16", "Voice 16", PL_PARAM_CHOICE, 0.0, 8.0, 0.0, 1.0,
                                   1, kHarmonySlotChoices, 9, "",
                                   "Voice slot 16 of Custom Choir (default Off).", "Harmony",
                                   PL_PARAM_STRUCTURAL_NO},
     /* WP-87a: Multi-voice MIDI-Out & MPE-Out. Appended at the end (total 105);
      * all existing IDs/choice indices remain unchanged. Default 0 keeps the
      * legacy Pitch Detect path 100 % bit-identical. */
     [PL_PARAM_MIDI_OUT_MODE] =
         {"midiOutMode", "MIDI Out Mode", PL_PARAM_CHOICE, 0.0, 2.0, 0.0, 1.0, 0,
          kMidiOutModeChoices, 3, "",
          "MIDI output mode: Pitch Detect (legacy mono on Ch 1), Voices (MIDI) "
          "(all 16 active voices on Ch 1, no per-voice bend), or Voices (MPE) "
          "(MPE Lower Zone on Ch 2-16 for up to 15 voices with per-voice bend "
          "and CC74 formant; voice 16 clipped with UI warning).",
          "MIDI", PL_PARAM_STRUCTURAL_NO},
     [PL_PARAM_MPE_OUT_BEND_RANGE] =
         {"mpeOutBendRange", "MPE Out Bend", PL_PARAM_INT, 1.0, 96.0, 48.0, 1.0, 0, NULL, 0, "st",
          "Per-voice pitch-bend range in semitones for Voices (MPE) output "
          "(1..96 st, default 48 st; announced via MPE RPN 0).",
          "MIDI", PL_PARAM_STRUCTURAL_NO},
     /* WP-87b: Incoming MPE / CLAP Note Expression mode. Appended at the end
      * (total 106); rows 1..105 remain byte-identical. Default 0 (Auto) keeps
      * all legacy MIDI paths 100 % bit-identical. */
     [PL_PARAM_MPE_IN_MODE] = {"mpeInMode", "MPE In", PL_PARAM_CHOICE, 0.0, 3.0, 0.0, 1.0, 0,
                               kMpeInModeChoices, 4, "",
                               "Incoming MPE mode (Auto: CLAP native + MIDI MCM handshake; "
                               "MPE 48/24/12 st: force MPE Lower Zone Ch 2-16).",
                               "MIDI", PL_PARAM_STRUCTURAL_NO}};

/* Bindet die Tabellengroesse an das Enum: fehlt/doppelt eine Zeile,
   schlaegt der Build fehl (statt still zu verrutschen). */
_Static_assert(PL_PARAM_COUNT == (int)(sizeof(kParams) / sizeof(kParams[0])),
               "PL_ParamId und kParams muessen dieselbe Anzahl haben");

/* Primaeres Zielmodul je PL_ParamId (Index = Enum-Wert). */
static const PL_ParamTarget kTargets[PL_PARAM_COUNT] = {
    [PL_PARAM_PITCH_SEMITONES] = PL_TARGET_ENGINE,
    [PL_PARAM_FFT_SIZE] = PL_TARGET_CODEC,
    [PL_PARAM_OVERSAMPLING] = PL_TARGET_CODEC,
    [PL_PARAM_A4] = PL_TARGET_DETECTOR,
    [PL_PARAM_FIXED_REFERENCE_NOTE] = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_CONFIDENCE_GATE] = PL_TARGET_DETECTOR,
    [PL_PARAM_PITCH_THRESHOLD] = PL_TARGET_DETECTOR,
    [PL_PARAM_MIDI_OUT_ENABLED] = PL_TARGET_MIDI_OUT,
    [PL_PARAM_BEND_RANGE] = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_PITCH_SOURCE] = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_PITCH_REFERENCE] = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_GLIDE_MS] = PL_TARGET_ENGINE,
    [PL_PARAM_MAX_VOICES] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_VOICE_MIX] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_DRY_WET] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_SPREAD] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_VELOCITY_FLOOR] = PL_TARGET_MIDI_OUT,
    [PL_PARAM_VELOCITY_CEILING] = PL_TARGET_MIDI_OUT,
    [PL_PARAM_ENGINE_MOTOR] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FORMANT_SHIFT] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FORMANT_MIX] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_PITCH_MIN_HZ] = PL_TARGET_DETECTOR,
    [PL_PARAM_PITCH_MAX_HZ] = PL_TARGET_DETECTOR,
    [PL_PARAM_LPC_ORDER] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_TRACKING_RESPONSIVENESS] = PL_TARGET_DETECTOR,
    [PL_PARAM_FORMANT_MODE] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_PSYNC_WINDOW_MS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_PITCH_WHEEL_RANGE] = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_VELOCITY_DEPTH] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_MOD_DEPTH_CENTS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_AFTERTOUCH_MODE] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_MULTIRES_SHORT_FFT] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_MULTIRES_SPLIT_HZ] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_BEATBOX_BYPASS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FORMANT_MODEL] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_KEY] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SCALE] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_VOICING] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_TRACK] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_CHORD_HOLD] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_PULL_SEC] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_AVOID_LEAD] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_1] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_2] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_3] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_4] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_5] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_6] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_7] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_8] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_MOTION] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HUMANIZE_AMOUNT] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HUMANIZE_TIMING_MS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HUMANIZE_DETUNE_CENTS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HUMANIZE_SCOOP] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HUMANIZE_DYNAMICS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HUMANIZE_FORMANT_SPREAD] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_STACK_SLOT_1] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_STACK_SLOT_2] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_STACK_SLOT_3] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_STACK_SLOT_4] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_STACK_SLOT_5] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_STACK_SLOT_6] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_STACK_SLOT_7] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_STACK_SLOT_8] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_STACK_FILL] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HUMANIZE_RETRIGGER_MS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_CHOIR_BASS_DB] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_CHOIR_AIR_DB] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_PORTAMENTO_MODE] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_DETECTION_PROFILE] = PL_TARGET_DETECTOR,
    [PL_PARAM_LEVEL_GATE_DB] = PL_TARGET_DETECTOR,
    [PL_PARAM_DETECTOR_SYNC_MS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_WET_ATTACK_SWELL_MS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_DETECTOR_SYNC_MODE] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_PITCH_DETECTOR] = PL_TARGET_DETECTOR,
    [PL_PARAM_REF_PITCH_DETECTOR] = PL_TARGET_DETECTOR,
    [PL_PARAM_REF_DETECTION_PROFILE] = PL_TARGET_DETECTOR,
    [PL_PARAM_REF_PITCH_MIN_HZ] = PL_TARGET_DETECTOR,
    [PL_PARAM_REF_PITCH_MAX_HZ] = PL_TARGET_DETECTOR,
    [PL_PARAM_REF_LEVEL_GATE_DB] = PL_TARGET_DETECTOR,
    [PL_PARAM_VOICE_UNISON] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_VOICE_CHARACTER] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FORMANT_LOOKAHEAD] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FREEZE_ACTIVE] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FREEZE_MODE] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FREEZE_PITCH_FOLLOW] = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_FREEZE_XFADE_PCT] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FREEZE_AUTO_LEVEL] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_SUSTAIN_MODE] = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_FREEZE_MIDI_CC] = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_ENV_ATTACK_MS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_ENV_DECAY_MS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_ENV_SUSTAIN_PCT] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_ENV_RELEASE_MS] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_9] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_10] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_11] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_12] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_13] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_14] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_15] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_HARMONY_SLOT_16] = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_MIDI_OUT_MODE] = PL_TARGET_MIDI_OUT,
    [PL_PARAM_MPE_OUT_BEND_RANGE] = PL_TARGET_MIDI_OUT,
    [PL_PARAM_MPE_IN_MODE] = PL_TARGET_POLY_ENGINE};

int pl_params_count(void)
{
    return (int)(sizeof(kParams) / sizeof(kParams[0]));
}

const PL_ParamDesc* pl_params_at(int index)
{
    if (index < 0 || index >= pl_params_count())
        return NULL;
    return &kParams[index];
}

const PL_ParamDesc* pl_params_find(const char* id)
{
    int i;
    if (id == NULL)
        return NULL;
    for (i = 0; i < pl_params_count(); ++i) {
        if (strcmp(kParams[i].id, id) == 0)
            return &kParams[i];
    }
    return NULL;
}

int pl_params_index_of(const char* id)
{
    int i;
    if (id == NULL)
        return -1;
    for (i = 0; i < pl_params_count(); ++i) {
        if (strcmp(kParams[i].id, id) == 0)
            return i;
    }
    return -1;
}

PL_ParamId pl_params_id_at(int index)
{
    if (index < 0 || index >= pl_params_count())
        return PL_PARAM_COUNT;
    return (PL_ParamId)index;
}

PL_ParamTarget pl_params_target(PL_ParamId id)
{
    if ((int)id < 0 || (int)id >= PL_PARAM_COUNT)
        return PL_TARGET_UNKNOWN;
    return kTargets[(int)id];
}

int pl_params_is_structural(PL_ParamId id, int detectorSyncMode)
{
    const PL_ParamDesc* d;
    if ((int)id < 0 || (int)id >= PL_PARAM_COUNT)
        return 0;
    d = &kParams[(int)id];
    if (d->structural == PL_PARAM_STRUCTURAL_YES)
        return 1;
    if (d->structural == PL_PARAM_STRUCTURAL_CONDITIONAL) {
        /* detectorSyncMs wirkt nur im Manual-Modus (PL_POLY_SYNC_MANUAL = 2). */
        return (id == PL_PARAM_DETECTOR_SYNC_MS
                && detectorSyncMode == 2) ? 1 : 0;
    }
    return 0;
}

/* --- Label-/Choice-API (WP-21) -------------------------------------------- */

const char* pl_params_label(PL_ParamId id)
{
    if ((int)id < 0 || (int)id >= PL_PARAM_COUNT)
        return NULL;
    return kParams[(int)id].label;
}

const char* pl_params_choice_label(PL_ParamId id, int index)
{
    const PL_ParamDesc* desc;
    if ((int)id < 0 || (int)id >= PL_PARAM_COUNT)
        return NULL;
    desc = &kParams[(int)id];
    if (desc->choices == NULL || index < 0 || index >= desc->nChoices)
        return NULL;
    return desc->choices[index];
}

const char* pl_params_choice_label_by_id(const char* id, int index)
{
    const PL_ParamDesc* desc = pl_params_find(id);
    if (desc == NULL)
        return NULL;
    return pl_params_choice_label((PL_ParamId)(desc - kParams), index);
}

/* --- Choice-Index -> Wert (eine Wahrheit) --------------------------------- */

int pl_params_fft_size_from_index(int choiceIndex)
{
    if (choiceIndex < 0) choiceIndex = 0;
    if (choiceIndex > 3) choiceIndex = 3;
    return 1024 << choiceIndex;   /* 1024, 2048, 4096, 8192 */
}

int pl_params_fft_option_from_index(int choiceIndex)
{
    if (choiceIndex < 0) choiceIndex = 0;
    if (choiceIndex > 3) choiceIndex = 3;
    /* PITCH_SHIFTER_FFTSIZE_1024 (=2) .. _8192 (=5). */
    return 2 + choiceIndex;
}

int pl_params_oversampling_from_index(int choiceIndex)
{
    if (choiceIndex < 0) choiceIndex = 0;
    if (choiceIndex > 1) choiceIndex = 1;
    return (choiceIndex == 0) ? 4 : 8;
}

int pl_params_oversampling_option_from_index(int choiceIndex)
{
    if (choiceIndex < 0) choiceIndex = 0;
    if (choiceIndex > 1) choiceIndex = 1;
    /* PITCH_SHIFTER_OSAMP_4 (=2), _8 (=3). */
    return 2 + choiceIndex;
}

int pl_params_choice_value(const PL_ParamDesc* desc, int choiceIndex)
{
    if (desc == NULL)
        return -1;
    if (strcmp(desc->id, "fftSize") == 0)
        return pl_params_fft_size_from_index(choiceIndex);
    if (strcmp(desc->id, "oversampling") == 0)
        return pl_params_oversampling_from_index(choiceIndex);

    if (choiceIndex < 0) choiceIndex = 0;
    if (desc->nChoices > 0 && choiceIndex >= desc->nChoices)
        choiceIndex = desc->nChoices - 1;
    return choiceIndex;
}
