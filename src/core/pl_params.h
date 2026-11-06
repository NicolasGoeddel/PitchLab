/*
 * PitchLab - Parameter-Deskriptor (WP-20).
 *
 * Reines C11, keine JUCE-/DPF-/Host-Includes (Schichtregel). Der Deskriptor
 * ist die einzige Wahrheit fuer IDs, Labels, Typen, Bereiche, Defaults,
 * Schrittweiten, Automatisierbarkeit, Choice-Reihenfolgen und Doku-Texte.
 *
 * Die Tabelle ist statisch, in konstanter Reihenfolge und ohne dynamische
 * Allokation verfuegbar.
 */
#ifndef PL_PARAMS_H
#define PL_PARAMS_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PL_PARAM_FLOAT = 0,
    PL_PARAM_INT,
    PL_PARAM_CHOICE,
    PL_PARAM_BOOL
} PL_ParamType;

/*
 * PL_ParamDesc
 *  - id          : stabile Parameter-ID (JUCE ParameterID, exakt wie bisher).
 *  - label       : Anzeigename (JUCE AudioParameter*-Name).
 *  - type        : PL_ParamType.
 *  - min/max/def : Bereich inkl. Default. Bei PL_PARAM_CHOICE/BOOL ist `def`
 *                  der Choice-Index bzw. 0/1.
 *  - step        : Schrittweite (bei Choice/Bool 1.0).
 *  - automatable : 1 = automatisierbar, 0 = nicht.
 *  - choices     : Choice-Strings (nur bei PL_PARAM_CHOICE), sonst NULL.
 *  - nChoices    : Anzahl der Choice-Strings (sonst 0).
 *  - unit        : Einheit fuer die Doku (z. B. "st", "Hz"); "" = keine.
 *  - doc         : Kurzbeschreibung/Wirkstelle fuer die Doku.
 *  - uiGroup     : UI-Gruppe (rein dokumentarisch).
 */
typedef struct PL_ParamDesc {
    const char*        id;
    const char*        label;
    PL_ParamType       type;
    double             min;
    double             max;
    double             def;
    double             step;
    int                automatable;
    const char* const* choices;
    int                nChoices;
    const char*        unit;
    const char*        doc;
    const char*        uiGroup;
} PL_ParamDesc;

/* Anzahl der Parameter. */
int pl_params_count(void);

/* Deskriptor am Index (0 .. pl_params_count()-1) oder NULL. */
const PL_ParamDesc* pl_params_at(int index);

/* Deskriptor zur ID oder NULL. */
const PL_ParamDesc* pl_params_find(const char* id);

/* Index zur ID oder -1. */
int pl_params_index_of(const char* id);

/*
 * Vereinheitlichte Choice-Index -> Wert-Abbildung (statt verstreuter
 * "+2"-Arithmetik).
 *
 *  - pl_params_fft_size_from_index      : 0..3 -> 1024, 2048, 4096, 8192
 *                                         (entspricht currentFftSize()).
 *  - pl_params_fft_option_from_index    : 0..3 -> Engine-Enum 2..5
 *                                         (PITCH_SHIFTER_FFTSIZE_1024..8192).
 *  - pl_params_oversampling_from_index  : 0..1 -> 4, 8   (currentOsamp()).
 *  - pl_params_oversampling_option_from_index : 0..1 -> Engine-Enum 2, 3
 *                                         (PITCH_SHIFTER_OSAMP_4, _8).
 *  - pl_params_choice_value             : generisch; liefert fuer fftSize den
 *                                         FFT-Groesswert, fuer oversampling den
 *                                         Faktor, sonst den (geklemmten) Index.
 */
int pl_params_fft_size_from_index(int choiceIndex);
int pl_params_fft_option_from_index(int choiceIndex);
int pl_params_oversampling_from_index(int choiceIndex);
int pl_params_oversampling_option_from_index(int choiceIndex);
int pl_params_choice_value(const PL_ParamDesc* desc, int choiceIndex);

#ifdef __cplusplus
}
#endif

#endif /* PL_PARAMS_H */
