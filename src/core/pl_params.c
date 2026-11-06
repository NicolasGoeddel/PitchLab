/*
 * PitchLab - Parameter-Deskriptor (WP-20).
 *
 * Reines C11 (siehe Schichtregel). Eine statische Tabelle ist die einzige
 * Wahrheit fuer alle 19 Parameter. Reihenfolge, IDs, Labels, Bereiche,
 * Defaults, Schrittweiten, Automatisierbarkeit und Choice-Reihenfolgen sind
 * exakt wie in der bisherigen createParameterLayout() bzw. den Editor-Strings.
 */
#include "pl_params.h"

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

/*
 * Kanonische Parametertabelle.
 * Reihenfolge = Registrierungsreihenfolge in createParameterLayout().
 * Bei PL_PARAM_CHOICE/BOOL ist `def` der Index (Choice) bzw. 0/1 (Bool).
 */
static const PL_ParamDesc kParams[] = {
    { "pitchSemitones", "Pitch (semitones)", PL_PARAM_FLOAT,
      -24.0, 24.0, 0.0, 0.01, 1, NULL, 0,
      "st", "Pitch als Halbtoene; intern 2^(st/12).", "Pitch" },
    { "fftSize", "FFT Size", PL_PARAM_CHOICE,
      0.0, 3.0, 2.0, 1.0, 0, kFftSizeChoices, 4,
      "", "FFT-Groesse (1024..8192), re-init im Message-Thread.", "Engine" },
    { "oversampling", "Oversampling", PL_PARAM_CHOICE,
      0.0, 1.0, 0.0, 1.0, 0, kOversamplingChoices, 2,
      "", "Oversampling-Faktor 4 oder 8.", "Engine" },
    { "a4", "A4 Reference", PL_PARAM_FLOAT,
      400.0, 480.0, 440.0, 0.1, 0, NULL, 0,
      "Hz", "Kammerton fuer die Detektion.", "Detection" },
    { "fixedReferenceNote", "Fixed Reference Note", PL_PARAM_INT,
      0.0, 127.0, 69.0, 1.0, 0, NULL, 0,
      "", "Referenznote des Fixed-A4-Modus (MIDI).", "Detection" },
    { "confidenceGate", "Confidence Gate", PL_PARAM_FLOAT,
      0.0, 1.0, 0.7, 0.01, 0, NULL, 0,
      "", "Konfidenz-Schwelle der Detektion.", "Detection" },
    { "pitchThreshold", "CMNDF Threshold", PL_PARAM_FLOAT,
      0.05, 0.5, 0.15, 0.001, 0, NULL, 0,
      "", "CMNDF-Schwelle der Tonhoehenerkennung.", "Detection" },
    { "midiOutEnabled", "MIDI Out", PL_PARAM_BOOL,
      0.0, 1.0, 1.0, 1.0, 1, NULL, 0,
      "", "MIDI-Out aktiv.", "MIDI" },
    { "bendRange", "Bend Range", PL_PARAM_INT,
      1.0, 24.0, 2.0, 1.0, 0, NULL, 0,
      "st", "Pitch-Bend-Bereich in Halbtoenen.", "MIDI" },
    { "pitchSource", "Pitch Source", PL_PARAM_CHOICE,
      0.0, 3.0, 0.0, 1.0, 0, kPitchSourceChoices, 4,
      "", "Quellmodus FREE/Input 2/MIDI_MONO/MIDI_POLY.", "Pitch" },
    { "pitchReference", "Pitch Reference", PL_PARAM_CHOICE,
      0.0, 2.0, 0.0, 1.0, 0, kPitchReferenceChoices, 3,
      "", "Referenzsemantik in MIDI-Modi.", "Pitch" },
    { "glideMs", "Glide", PL_PARAM_FLOAT,
      0.0, 300.0, 80.0, 1.0, 1, NULL, 0,
      "ms", "Glide-Zeitkonstante (0 = aus).", "Pitch" },
    { "maxVoices", "Max Voices", PL_PARAM_INT,
      1.0, 8.0, 4.0, 1.0, 0, NULL, 0,
      "", "Maximale Stimmenzahl (1..PL_MAX_VOICES).", "Poly" },
    { "voiceMix", "Voice Mix", PL_PARAM_CHOICE,
      0.0, 2.0, 0.0, 1.0, 0, kVoiceMixChoices, 3,
      "", "Voice-Mix-Normierung.", "Poly" },
    { "dryWet", "Dry/Wet", PL_PARAM_FLOAT,
      0.0, 100.0, 100.0, 0.1, 1, NULL, 0,
      "%", "Dry/Wet-Mischung.", "Mix" },
    { "spread", "Spread", PL_PARAM_FLOAT,
      0.0, 100.0, 35.0, 0.1, 1, NULL, 0,
      "%", "Panning-Spreizung nach Tonhoehe.", "Mix" },
    { "carrierLevel", "Carrier Level", PL_PARAM_FLOAT,
      -60.0, 12.0, 0.0, 0.1, 1, NULL, 0,
      "dB", "Carrier-/Ausgangspegel (-60 = -inf).", "Mix" },
    { "velocityFloor", "Velocity Floor", PL_PARAM_FLOAT,
      -90.0, -12.0, -48.0, 0.1, 1, NULL, 0,
      "dBFS", "Untere Schwelle der Velocity-Kennlinie.", "Velocity" },
    { "velocityCeiling", "Velocity Ceiling", PL_PARAM_FLOAT,
      -30.0, 0.0, -6.0, 0.1, 1, NULL, 0,
      "dBFS", "Obere Schwelle der Velocity-Kennlinie.", "Velocity" }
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
