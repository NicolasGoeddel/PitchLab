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
    { "4", "8" };
static const char* const kPitchSourceChoices[] =
    { "FREE", "Input 2", "MIDI_MONO", "MIDI_POLY" };
static const char* const kPitchReferenceChoices[] =
    { "Snap to Note", "Follow Input", "Fixed A4" };
static const char* const kVoiceMixChoices[] =
    { "SUM_1_OVER_N", "SUM_1_OVER_SQRT_N", "AUTO_AGC" };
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
    { "Aus", "Bewahren", "Entfernen" };
/* Paket H: Formant-Modellwahl. 0 = Nativ, danach alle einkompilierten
 * Modellnamen (in beiden Builds identisch -> portable Presets). */
static const char* const kFormantModelChoices[] = {
    "Nativ",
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
};
/* Paket M: Aftertouch-Ziel (0 = Aus, 1 = Lautstaerke, 2 = Vibrato). */
static const char* const kAftertouchModeChoices[] =
    { "Aus", "Lautstaerke", "Vibrato" };
/* Paket F.1c: Multi-Res Hochband-FFT-Auswahl (0 = Auto, 1..3 = fest). */
static const char* const kMultiResShortFftChoices[] =
    { "Auto", "512", "1024", "2048" };
/* Paket G/H: Beatbox-Modus (0 = Aus, 1 = Nativ, 2..M = NN-Modelle). */
static const char* const kBeatboxBypassChoices[] = {
    "Aus", "Nativ",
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
static const PL_ParamDesc kParams[] = {
    [PL_PARAM_PITCH_SEMITONES] =
    { "pitchSemitones", "Pitch (semitones)", PL_PARAM_FLOAT,
      -24.0, 24.0, 0.0, 0.01, 1, NULL, 0,
      "st", "Pitch als Halbtoene; intern 2^(st/12).", "Pitch" },
    [PL_PARAM_FFT_SIZE] =
    { "fftSize", "FFT Size", PL_PARAM_CHOICE,
      0.0, 3.0, 2.0, 1.0, 0, kFftSizeChoices, 4,
      "", "FFT-Groesse (1024..8192), re-init im Message-Thread.", "Engine" },
    [PL_PARAM_OVERSAMPLING] =
    { "oversampling", "Oversampling", PL_PARAM_CHOICE,
      0.0, 1.0, 0.0, 1.0, 0, kOversamplingChoices, 2,
      "", "Oversampling-Faktor 4 oder 8.", "Engine" },
    [PL_PARAM_A4] =
    { "a4", "A4 Reference", PL_PARAM_FLOAT,
      400.0, 480.0, 440.0, 0.1, 0, NULL, 0,
      "Hz", "Kammerton fuer die Detektion.", "Detection" },
    [PL_PARAM_FIXED_REFERENCE_NOTE] =
    { "fixedReferenceNote", "Fixed Reference Note", PL_PARAM_INT,
      0.0, 127.0, 69.0, 1.0, 0, NULL, 0,
      "", "Referenznote des Fixed-A4-Modus (MIDI).", "Detection" },
    [PL_PARAM_CONFIDENCE_GATE] =
    { "confidenceGate", "Confidence Gate", PL_PARAM_FLOAT,
      0.0, 1.0, 0.7, 0.01, 0, NULL, 0,
      "", "Konfidenz-Schwelle der Detektion.", "Detection" },
    [PL_PARAM_PITCH_THRESHOLD] =
    { "pitchThreshold", "CMNDF Threshold", PL_PARAM_FLOAT,
      0.05, 0.5, 0.15, 0.001, 0, NULL, 0,
      "", "CMNDF-Schwelle der Tonhoehenerkennung.", "Detection" },
    [PL_PARAM_MIDI_OUT_ENABLED] =
    { "midiOutEnabled", "MIDI Out", PL_PARAM_BOOL,
      0.0, 1.0, 1.0, 1.0, 1, NULL, 0,
      "", "MIDI-Out aktiv.", "MIDI" },
    [PL_PARAM_BEND_RANGE] =
    { "bendRange", "Bend Range", PL_PARAM_INT,
      1.0, 24.0, 2.0, 1.0, 0, NULL, 0,
      "st", "Pitch-Bend-Bereich in Halbtoenen.", "MIDI" },
    [PL_PARAM_PITCH_SOURCE] =
    { "pitchSource", "Pitch Source", PL_PARAM_CHOICE,
      0.0, 3.0, 0.0, 1.0, 0, kPitchSourceChoices, 4,
      "", "Quellmodus FREE/Input 2/MIDI_MONO/MIDI_POLY.", "Pitch" },
    [PL_PARAM_PITCH_REFERENCE] =
    { "pitchReference", "Pitch Reference", PL_PARAM_CHOICE,
      0.0, 2.0, 0.0, 1.0, 0, kPitchReferenceChoices, 3,
      "", "Referenzsemantik in MIDI-Modi.", "Pitch" },
    [PL_PARAM_GLIDE_MS] =
    { "glideMs", "Glide", PL_PARAM_FLOAT,
      0.0, 300.0, 80.0, 1.0, 1, NULL, 0,
      "ms", "Glide-Zeitkonstante (0 = aus).", "Pitch" },
    [PL_PARAM_MAX_VOICES] =
    { "maxVoices", "Max Voices", PL_PARAM_INT,
      1.0, 16.0, 4.0, 1.0, 0, NULL, 0,
      "", "Maximale Stimmenzahl (1..PL_MAX_VOICES).", "Poly" },
    [PL_PARAM_VOICE_MIX] =
    { "voiceMix", "Voice Mix", PL_PARAM_CHOICE,
      0.0, 2.0, 0.0, 1.0, 0, kVoiceMixChoices, 3,
      "", "Voice-Mix-Normierung.", "Poly" },
    [PL_PARAM_DRY_WET] =
    { "dryWet", "Dry/Wet", PL_PARAM_FLOAT,
      0.0, 100.0, 100.0, 0.1, 1, NULL, 0,
      "%", "Dry/Wet-Mischung.", "Mix" },
    [PL_PARAM_SPREAD] =
    { "spread", "Spread", PL_PARAM_FLOAT,
      0.0, 100.0, 35.0, 0.1, 1, NULL, 0,
      "%", "Panning-Spreizung nach Tonhoehe.", "Mix" },
    [PL_PARAM_VELOCITY_FLOOR] =
    { "velocityFloor", "Velocity Floor", PL_PARAM_FLOAT,
      -90.0, -12.0, -48.0, 0.1, 1, NULL, 0,
      "dBFS", "Untere Schwelle der Velocity-Kennlinie.", "Velocity" },
    [PL_PARAM_VELOCITY_CEILING] =
    { "velocityCeiling", "Velocity Ceiling", PL_PARAM_FLOAT,
      -30.0, 0.0, -6.0, 0.1, 1, NULL, 0,
      "dBFS", "Obere Schwelle der Velocity-Kennlinie.", "Velocity" },
    [PL_PARAM_ENGINE_MOTOR] =
    { "engineMotor", "Engine Motor", PL_PARAM_CHOICE,
      0.0, 4.0, 0.0, 1.0, 0, kEngineMotorChoices, 5,
      "", "Klangmotor der Poly-Engine: Phase Vocoder (bisher), PSOLA, "
      "Pitch-Sync FFT, WSOLA oder Multi-Res FFT.", "Engine" },
    /* WP-62: Wirkt nur im PSOLA-Motor mit Formant-Modus PRESERVE. */
    [PL_PARAM_FORMANT_SHIFT] =
    { "formantShiftRatio", "Formant Shift", PL_PARAM_FLOAT,
      0.0, 100.0, 100.0, 1.0, 1, NULL, 0,
      "%", "Formant-Erhalt: 100 % = Huelle bleibt, 0 % = wandert mit.", "Engine" },
    /* WP-70a: Wirkt nur im PSOLA-Motor mit Formant-Modus PRESERVE. */
    [PL_PARAM_FORMANT_MIX] =
    { "formantMix", "Formant Amount", PL_PARAM_FLOAT,
      0.0, 100.0, 100.0, 1.0, 1, NULL, 0,
      "%", "Praegestaerke der Formant-Stufe: 100 % = voll, 0 % = neutral.", "Engine" },
    /* WP-62-Rest: Suchbereich der Tonhoehenerkennung. min < max wird im
     * Detektor gegenseitig abgesichert (Klemmen statt undefiniert rechnen). */
    [PL_PARAM_PITCH_MIN_HZ] =
    { "pitchMinHz", "Pitch Min", PL_PARAM_FLOAT,
      20.0, 500.0, 25.0, 1.0, 0, NULL, 0,
      "Hz", "Untere Grenze der Tonhoehenerkennung.", "Detection" },
    [PL_PARAM_PITCH_MAX_HZ] =
    { "pitchMaxHz", "Pitch Max", PL_PARAM_FLOAT,
      500.0, 2000.0, 1200.0, 1.0, 0, NULL, 0,
      "Hz", "Obere Grenze der Tonhoehenerkennung.", "Detection" },
    /* WP-62-Rest: LPC-Ordnung. Rekonfiguration, deshalb nicht automatisierbar. */
    [PL_PARAM_LPC_ORDER] =
    { "lpcOrder", "LPC Order", PL_PARAM_INT,
      4.0, 64.0, 64.0, 1.0, 0, NULL, 0,
      "", "Ordnung des LPC-Analysefilters (4..64).", "Engine" },
    /* WP-62-Rest: Zeitverhalten der F0-Nachfuehrung. 1.0 = bisheriges
     * Verhalten, >1 = traeger, <1 = flinker. */
    [PL_PARAM_TRACKING_RESPONSIVENESS] =
    { "trackingResponsiveness", "Tracking", PL_PARAM_FLOAT,
      0.2, 4.0, 1.0, 0.05, 1, NULL, 0,
      "x", "Zeitverhalten der F0-Nachfuehrung: >1 traeger, <1 flinker.", "Detection" },
    /* WP-61: Betriebsart der Formant-Stufe als echter Deskriptor-Parameter
     * (statt des frueheren experimentellen UI-Schalters). Default aus = 0
     * haelt den Pfad bit-identisch (A/B-Null). Im PSOLA-Motor ist "entfernen"
     * technisch nicht moeglich und wird wie "aus" behandelt. */
    [PL_PARAM_FORMANT_MODE] =
    { "formantMode", "Formant Mode", PL_PARAM_CHOICE,
      0.0, 2.0, 0.0, 1.0, 0, kFormantModeChoices, 3,
      "", "Formant-Stufe: Aus / Bewahren / Entfernen. Die Modellwahl "
          "(Nativ oder NN) erfolgt ueber `formantModel`.", "Engine" },
    /* Pitch-synchrone FFT: Obergrenze der Fensterlaenge in Millisekunden.
     * Konfigurationszeit (Latenz haengt davon ab), daher nicht automatisierbar.
     * Default 40 ms: deckt im Analysefenster rund 3 Perioden bis ~75 Hz ab
     * (bassfest genug fuer C3) und bleibt mit ~63 ms unter der Latenz des
     * bisherigen Vocoders (128 + 4096). */
    [PL_PARAM_PSYNC_WINDOW_MS] =
    { "psyncWindowMs", "Pitch-Sync Window", PL_PARAM_FLOAT,
      5.0, 200.0, 40.0, 1.0, 0, NULL, 0,
      "ms", "Obergrenze der Fensterlaenge der pitch-synchronen FFT-Engine; "
      "legt zugleich die konstante Latenz fest.", "Engine" },
    /* Paket M: MIDI-Expressivitaet (unabhaengig vom MIDI-Out-Bend). */
    [PL_PARAM_PITCH_WHEEL_RANGE] =
    { "pitchWheelRange", "Pitch-Wheel Range", PL_PARAM_INT,
      0.0, 24.0, 2.0, 1.0, 0, NULL, 0,
      "st", "Eingehender MIDI-Pitch-Wheel-Bereich in Halbtoenen (0 = aus, 1..24 = +/-N st).", "MIDI" },
    [PL_PARAM_VELOCITY_DEPTH] =
    { "velocityDepth", "Velocity Depth", PL_PARAM_FLOAT,
      0.0, 100.0, 0.0, 1.0, 1, NULL, 0,
      "%", "Stufenlose Velocity-zu-Lautstaerke-Tiefe je Stimme (0 % = aus, 100 % = volle Dynamik).", "MIDI" },
    [PL_PARAM_MOD_DEPTH_CENTS] =
    { "modDepthCents", "Mod Depth", PL_PARAM_FLOAT,
      0.0, 200.0, 50.0, 1.0, 1, NULL, 0,
      "ct", "Maximale Vibrato-Tiefe durch Mod-Wheel (CC1) und Aftertouch in Cents.", "MIDI" },
    [PL_PARAM_AFTERTOUCH_MODE] =
    { "aftertouchMode", "Aftertouch", PL_PARAM_CHOICE,
      0.0, 2.0, 0.0, 1.0, 0, kAftertouchModeChoices, 3,
      "", "Aftertouch-Ziel (Channel Pressure / Poly Aftertouch): Aus / Lautstaerke / Vibrato.", "MIDI" },
    /* Paket F.1c: Multi-Res FFT Konfiguration (Hochband-FFT + Split-Hz). */
    [PL_PARAM_MULTIRES_SHORT_FFT] =
    { "multiResShortFft", "Multi-Res Short FFT", PL_PARAM_CHOICE,
      0.0, 3.0, 0.0, 1.0, 0, kMultiResShortFftChoices, 4,
      "", "FFT-Groesse des Hochbands im Multi-Res-Motor: Auto (1024 <= 50 kHz, 2048 > 50 kHz) oder fest 512/1024/2048 (< FFT Size).", "Engine" },
    [PL_PARAM_MULTIRES_SPLIT_HZ] =
    { "multiResSplitHz", "Multi-Res Split", PL_PARAM_FLOAT,
      400.0, 4000.0, 1400.0, 10.0, 1, NULL, 0,
      "Hz", "Uebergangsfrequenz zwischen Tief- und Hochband im Multi-Res-Motor (400..4000 Hz, live).", "Engine" },
    /* Paket G/H: Beatbox-Trennung vor den Stimmen. */
    [PL_PARAM_BEATBOX_BYPASS] =
    { "beatboxBypass", "Beatbox Bypass", PL_PARAM_CHOICE,
      0.0, (double)(1 + PL_BBNN_MODEL_COUNT), 0.0, 1.0, 0,
      kBeatboxBypassChoices, 2 + PL_BBNN_MODEL_COUNT,
      "", "Echtzeit-Beatbox-/Gesangs-Trennung: Aus / Nativ (DSP) / "
          "NN-Modell. Kicks/Snares/HiHats werden ungepitcht mit +0 dB "
          "durchgeleitet (+21 ms Latenz bei An).", "Engine" },
    /* Paket H: Formant-NN-Modellwahl; 0 = Nativ (klassische LPC-Kette). */
    [PL_PARAM_FORMANT_MODEL] =
    { "formantModel", "Formant Model", PL_PARAM_CHOICE,
      0.0, (double)PL_FNN_MODEL_COUNT, 0.0, 1.0, 0,
      kFormantModelChoices, 1 + PL_FNN_MODEL_COUNT,
      "", "Formant-Modell: Nativ oder ein einkompiliertes NN-Modell. "
          "Wirkt bei `formantMode == Bewahren`; Wechsel nur per Zeiger.", "Formant" }
};

/* Bindet die Tabellengroesse an das Enum: fehlt/doppelt eine Zeile,
   schlaegt der Build fehl (statt still zu verrutschen). */
_Static_assert(PL_PARAM_COUNT == (int)(sizeof(kParams) / sizeof(kParams[0])),
               "PL_ParamId und kParams muessen dieselbe Anzahl haben");

/* Primaeres Zielmodul je PL_ParamId (Index = Enum-Wert). */
static const PL_ParamTarget kTargets[PL_PARAM_COUNT] = {
    [PL_PARAM_PITCH_SEMITONES]      = PL_TARGET_ENGINE,
    [PL_PARAM_FFT_SIZE]             = PL_TARGET_CODEC,
    [PL_PARAM_OVERSAMPLING]         = PL_TARGET_CODEC,
    [PL_PARAM_A4]                   = PL_TARGET_DETECTOR,
    [PL_PARAM_FIXED_REFERENCE_NOTE] = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_CONFIDENCE_GATE]      = PL_TARGET_DETECTOR,
    [PL_PARAM_PITCH_THRESHOLD]      = PL_TARGET_DETECTOR,
    [PL_PARAM_MIDI_OUT_ENABLED]     = PL_TARGET_MIDI_OUT,
    [PL_PARAM_BEND_RANGE]           = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_PITCH_SOURCE]         = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_PITCH_REFERENCE]      = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_GLIDE_MS]             = PL_TARGET_ENGINE,
    [PL_PARAM_MAX_VOICES]           = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_VOICE_MIX]            = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_DRY_WET]              = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_SPREAD]               = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_VELOCITY_FLOOR]       = PL_TARGET_MIDI_OUT,
    [PL_PARAM_VELOCITY_CEILING]     = PL_TARGET_MIDI_OUT,
    [PL_PARAM_ENGINE_MOTOR]         = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FORMANT_SHIFT]        = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FORMANT_MIX]          = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_PITCH_MIN_HZ]         = PL_TARGET_DETECTOR,
    [PL_PARAM_PITCH_MAX_HZ]         = PL_TARGET_DETECTOR,
    [PL_PARAM_LPC_ORDER]            = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_TRACKING_RESPONSIVENESS] = PL_TARGET_DETECTOR,
    [PL_PARAM_FORMANT_MODE]         = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_PSYNC_WINDOW_MS]      = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_PITCH_WHEEL_RANGE]    = PL_TARGET_FACTOR_RESOLVER,
    [PL_PARAM_VELOCITY_DEPTH]       = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_MOD_DEPTH_CENTS]      = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_AFTERTOUCH_MODE]      = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_MULTIRES_SHORT_FFT]   = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_MULTIRES_SPLIT_HZ]    = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_BEATBOX_BYPASS]       = PL_TARGET_POLY_ENGINE,
    [PL_PARAM_FORMANT_MODEL]        = PL_TARGET_POLY_ENGINE
};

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
