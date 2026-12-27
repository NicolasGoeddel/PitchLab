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

/* Audit E / P1.8b: strukturelle Wirkung eines Parameters (Design/SSOT).
 * Strukturelle Parameter koennen die Engine-/Latenzgeometrie aendern und
 * loesen deshalb im Adapter einen Rebuild-Hinweis (Swap-Flash) aus. */
typedef enum {
    PL_PARAM_STRUCTURAL_NO          = 0,
    PL_PARAM_STRUCTURAL_YES         = 1,
    PL_PARAM_STRUCTURAL_CONDITIONAL = 2  /* z. B. detectorSyncMs in Manual */
} PL_ParamStructural;

/*
 * Stabile Parameter-IDs (WP-20 Teil B).
 *
 * ACHTUNG: Die Reihenfolge entspricht exakt der Tabellenreihenfolge in
 * pl_params.c und ist der Vertrag fuer State-Mapping und Host-Adapter.
 * Diese Reihenfolge NIEMALS aendern oder umsortieren. Neue Parameter
 * ausschliesslich am Ende (vor PL_PARAM_COUNT) anhaengen und in der Tabelle
 * per Designated Initializer an dieselbe Stelle binden.
 */
typedef enum {
    PL_PARAM_PITCH_SEMITONES = 0,
    PL_PARAM_FFT_SIZE,
    PL_PARAM_OVERSAMPLING,
    PL_PARAM_A4,
    PL_PARAM_FIXED_REFERENCE_NOTE,
    PL_PARAM_CONFIDENCE_GATE,
    PL_PARAM_PITCH_THRESHOLD,
    PL_PARAM_MIDI_OUT_ENABLED,
    PL_PARAM_BEND_RANGE,
    PL_PARAM_PITCH_SOURCE,
    PL_PARAM_PITCH_REFERENCE,
    PL_PARAM_GLIDE_MS,
    PL_PARAM_MAX_VOICES,
    PL_PARAM_VOICE_MIX,
    PL_PARAM_DRY_WET,
    PL_PARAM_SPREAD,
    PL_PARAM_VELOCITY_FLOOR,
    PL_PARAM_VELOCITY_CEILING,
    /* WP-48b: Klangmotor der Poly-Engine (0 = Phase Vocoder, 1 = PSOLA).
     * Neu am Ende angehaengt; die bestehenden IDs und Choice-Indizes bleiben
     * unveraendert. */
    PL_PARAM_ENGINE_MOTOR,
    /* WP-62: Formant-Shift in Prozent. 100 % = Spektralhuelle bleibt stehen
     * (Formant-Erhalt), 0 % = sie wandert mit der Tonhoehe (Chipmunk).
     * Neu am Ende angehaengt; die bestehenden IDs und Choice-Indizes bleiben
     * unveraendert. */
    PL_PARAM_FORMANT_SHIFT,
    /* WP-70a: Praegestaerke der Formant-Stufe in Prozent. 100 % = voller
     * Formant-Erhalt, 0 % = neutral (kein Filter). Neu am Ende angehaengt. */
    PL_PARAM_FORMANT_MIX,
    /* WP-62-Rest: untere/obere Grenze der Tonhoehenerkennung in Hz. Neu am
     * Ende angehaengt; die bestehenden IDs und Choice-Indizes bleiben
     * unveraendert. */
    PL_PARAM_PITCH_MIN_HZ,
    PL_PARAM_PITCH_MAX_HZ,
    /* WP-62-Rest: Ordnung des LPC-Analysefilters (4..64). Neu am Ende. */
    PL_PARAM_LPC_ORDER,
    /* WP-62-Rest: Zeitverhalten der F0-Nachfuehrung (Glaettungs-Multiplikator,
     * 1.0 = bisheriges Verhalten). Neu am Ende. */
    PL_PARAM_TRACKING_RESPONSIVENESS,
    /* WP-61: Betriebsart der Formant-Stufe. Neu am Ende; die Choice-Indizes
     * 0 = aus, 1 = bewahren, 2 = entfernen stehen ab dem ersten Commit fest
     * und duerfen nicht mehr umsortiert werden. Default 0 haelt den A/B-Null. */
    PL_PARAM_FORMANT_MODE,
    /* Pitch-synchrone FFT-Engine: Obergrenze der Fensterlaenge in ms. Neu am
     * Ende; die bestehenden IDs und Choice-Indizes bleiben unveraendert. */
    PL_PARAM_PSYNC_WINDOW_MS,
    /* Paket M: MIDI-Expressivitaet (Pitch-Wheel-Bereich, Velocity-Tiefe,
     * Mod-Wheel-/Aftertouch-Vibrato-Tiefe, Aftertouch-Ziel). Am Ende
     * angehaengt; bestehende IDs und Choice-Indizes bleiben unveraendert. */
    PL_PARAM_PITCH_WHEEL_RANGE,
    PL_PARAM_VELOCITY_DEPTH,
    PL_PARAM_MOD_DEPTH_CENTS,
    PL_PARAM_AFTERTOUCH_MODE,
    /* Paket F.1c: Multi-Res FFT Feinsteuerung (Lab-Controls, immer am Ende). */
    PL_PARAM_MULTIRES_SHORT_FFT,
    PL_PARAM_MULTIRES_SPLIT_HZ,
    /* Paket G/H: Beatbox-Trennung: 0 = Aus, 1 = Nativ, 2..M = NN-Modelle. */
    PL_PARAM_BEATBOX_BYPASS,
    /* Paket H: Formant-NN-Modell (0 = Nativ, 1..N = einkompilierte Modelle). */
    PL_PARAM_FORMANT_MODEL,
    /* WP-81a: diatonischer Skalen-Harmonizer. Ausschliesslich am Ende
     * angehaengt; bestehende IDs und Choice-Indizes 0..3 bleiben unveraendert. */
    PL_PARAM_HARMONY_KEY,
    PL_PARAM_HARMONY_SCALE,
    PL_PARAM_HARMONY_VOICING,
    PL_PARAM_HARMONY_TRACK,
    /* WP-81b: haelt den erkannten MIDI-Akkord nach dem Loslassen. Am Ende
     * angehaengt; alle bestehenden IDs und Choice-Indizes bleiben unveraendert. */
    PL_PARAM_HARMONY_CHORD_HOLD,
    /* WP-81c: Choir-Register, Pitch Pull, Avoid Lead und vier freie
     * Custom-Choir-Slots. Ausschliesslich am Ende angehaengt (gesamt 46). */
    PL_PARAM_HARMONY_PULL_SEC,
    PL_PARAM_HARMONY_AVOID_LEAD,
    PL_PARAM_HARMONY_SLOT_1,
    PL_PARAM_HARMONY_SLOT_2,
    PL_PARAM_HARMONY_SLOT_3,
    PL_PARAM_HARMONY_SLOT_4,
    /* WP-81d: vier weitere Custom-Choir-Slots (gesamt 50 Parameter).
     * Ausschliesslich am Ende; alle bestehenden IDs bleiben unveraendert. */
    PL_PARAM_HARMONY_SLOT_5,
    PL_PARAM_HARMONY_SLOT_6,
    PL_PARAM_HARMONY_SLOT_7,
    PL_PARAM_HARMONY_SLOT_8,
    /* WP-81e: Choir Motion (0..100 %), wie ruhig das Pad bzw. wie stark die
     * Oberstimmen der Melodie folgen. Ausschliesslich am Ende (nach WP-81e
     * insgesamt 51); alle bestehenden IDs und Choice-Indizes bleiben
     * unveraendert. */
    PL_PARAM_HARMONY_MOTION,
    /* WP-82: Voice-Humanizing. Fuenf neue Parameter, ausschliesslich am Ende
     * (gesamt 56); alle bestehenden IDs und Choice-Indizes bleiben unveraendert.
     * Default 0 % haelt den Audio-Pfad bit-identisch. */
    PL_PARAM_HUMANIZE_AMOUNT,
    PL_PARAM_HUMANIZE_TIMING_MS,
    PL_PARAM_HUMANIZE_DETUNE_CENTS,
    PL_PARAM_HUMANIZE_SCOOP,
    PL_PARAM_HUMANIZE_DYNAMICS,
    /* WP-92: Choir Tone (zwei Wet-Bus-Shelves) und polyphones Portamento.
     * Ausschliesslich am Ende angehaengt (gesamt 59; WP-95 ergaenzt auf 61);
     * alle bestehenden IDs und Choice-Indizes bleiben unveraendert. Default
     * 0 dB bzw. Off haelt die Audio-Referenzdateien bit-identisch. */
    PL_PARAM_CHOIR_BASS_DB,
    PL_PARAM_CHOIR_AIR_DB,
    PL_PARAM_PORTAMENTO_MODE,
    /* WP-95: Quell-spezifische Erkennung (Vocal/Bass) und Eingangspegel-Gate.
     * Ausschliesslich am Ende angehaengt (gesamt 61); bestehende IDs und
     * Choice-Indizes bleiben unveraendert. Default Vocal + -66 dBFS haelt die
     * Audio-Referenzdateien bit-identisch. */
    PL_PARAM_DETECTION_PROFILE,
    PL_PARAM_LEVEL_GATE_DB,
    /* WP-96: Detector Sync (Ziel-Latenz-Lookahead) und Wet Attack Swell.
     * Ausschliesslich am Ende angehaengt (gesamt 63); bestehende IDs und
     * Choice-Indizes bleiben unveraendert. Default 0 ms haelt die
     * Audio-Referenzdateien bit-identisch. */
    PL_PARAM_DETECTOR_SYNC_MS,
    PL_PARAM_WET_ATTACK_SWELL_MS,
    /* WP-96b: Betriebsart Off/Auto/Manual. Ausschliesslich am Ende (gesamt 64);
     * die WP-96-Indizes 61/62 und alle bestehenden IDs bleiben unveraendert.
     * Default Off haelt die Audio-Referenzdateien bit-identisch. */
    PL_PARAM_DETECTOR_SYNC_MODE,
    /* WP-97: Umschaltbare Tonhoehen-Erkennung und getrennte Input-1-/Input-2-
     * (Sidechain-)Konfiguration. Ausschliesslich am Ende angehaengt (gesamt 70);
     * alle bestehenden IDs und Choice-Indizes bleiben unveraendert. Defaults
     * (YIN / Vocal / 25..1200 Hz / -66 dBFS) halten die Audio-Referenzdateien
     * bit-identisch. */
    PL_PARAM_PITCH_DETECTOR,
    PL_PARAM_REF_PITCH_DETECTOR,
    PL_PARAM_REF_DETECTION_PROFILE,
    PL_PARAM_REF_PITCH_MIN_HZ,
    PL_PARAM_REF_PITCH_MAX_HZ,
    PL_PARAM_REF_LEVEL_GATE_DB,
    /* WP-98: Per-Stimme-Formantspreizung. Ausschliesslich am Ende (gesamt 71);
     * alle bestehenden IDs und Choice-Indizes bleiben unveraendert. Default
     * 0 % haelt jede Audio-Referenzdatei bit-identisch. */
    PL_PARAM_HUMANIZE_FORMANT_SPREAD,
    /* WP-99: Fixed Stack (Pitch Mode 6). Acht Halbton-Offsets plus der
     * Fill-Schalter; WP-99c ergaenzt den Attack-Retrigger (gesamt 81). Alle
     * bestehenden IDs und Choice-Indizes bleiben unveraendert. Defaults
     * (Slot 1 = 0 st, Slots 2..8 = Off, Fill = On, Retrigger = 0 ms) halten
     * jede bestehende Audio-Referenzdatei bit-identisch. */
    PL_PARAM_STACK_SLOT_1,
    PL_PARAM_STACK_SLOT_2,
    PL_PARAM_STACK_SLOT_3,
    PL_PARAM_STACK_SLOT_4,
    PL_PARAM_STACK_SLOT_5,
    PL_PARAM_STACK_SLOT_6,
    PL_PARAM_STACK_SLOT_7,
    PL_PARAM_STACK_SLOT_8,
    PL_PARAM_STACK_FILL,
    /* WP-99c: Universeller Attack-Retrigger (0 = Off, 5..200 ms). Nach einer
     * stimmlosen Pause von mindestens diesem Wert loest der naechste
     * stimmhafte Einsatz den Humanizer erneut aus. Ausschliesslich am Ende
     * angehaengt; 0 ms ist ein bit-identischer Bypass. */
    PL_PARAM_HUMANIZE_RETRIGGER_MS,
    /* WP-100: Unison-Doubling & Voice-Fill fuer MIDI Poly, MIDI Mono, Scale
     * und MIDI Chord. Ausschliesslich am Ende angehaengt (gesamt 82); Default
     * 0 = Off (1x) haelt jede Audio-Referenzdatei 100 % bit-identisch. */
    PL_PARAM_VOICE_UNISON,
    /* WP-110: Voice Character (Residual-Timbre-Shaping). Ausschliesslich am
     * Ende angehaengt (gesamt 83); Default 0 % ist ein bit-identischer Bypass. */
    PL_PARAM_VOICE_CHARACTER,
    /* WP-111: optionaler zentrierter Whitening-Lookahead (+6,7 ms @ 48 kHz)
     * fuer die vier LPC-Motoren. Ausschliesslich am Ende angehaengt (gesamt
     * 84); Default 0 (Off) haelt Latenz und Referenzen bit-identisch. */
    PL_PARAM_FORMANT_LOOKAHEAD,
    /* WP-114 / WP-114b: Audio Freeze / Playable Vocal Synth & per-voice ADSR.
     * Elf neue Parameter, ausschliesslich am Ende angehaengt (gesamt 95).
     * Alle bestehenden IDs/Choice-Indizes bleiben unveraendert; Defaults sind
     * ein 100 % bit-identischer Bypass. WP-114b verfeinert nur die elf
     * Freeze-/ADSR-Parameter vor dem Merge nach main. */
    PL_PARAM_FREEZE_ACTIVE,
    PL_PARAM_FREEZE_MODE,
    PL_PARAM_FREEZE_PITCH_FOLLOW,
    PL_PARAM_FREEZE_XFADE_PCT,
    PL_PARAM_FREEZE_AUTO_LEVEL,
    PL_PARAM_SUSTAIN_MODE,
    PL_PARAM_FREEZE_MIDI_CC,
    PL_PARAM_ENV_ATTACK_MS,
    PL_PARAM_ENV_DECAY_MS,
    PL_PARAM_ENV_SUSTAIN_PCT,
    PL_PARAM_ENV_RELEASE_MS,
    /* WP-116: Custom Choir slots 9..16 (total 16 voices matching PL_MAX_VOICES).
     * Appended at the end (total 103); existing IDs/indices 0..94 unchanged.
     * Default 0 (Off) keeps all existing presets and audio baselines 100 %
     * bit-identical. */
    PL_PARAM_HARMONY_SLOT_9,
    PL_PARAM_HARMONY_SLOT_10,
    PL_PARAM_HARMONY_SLOT_11,
    PL_PARAM_HARMONY_SLOT_12,
    PL_PARAM_HARMONY_SLOT_13,
    PL_PARAM_HARMONY_SLOT_14,
    PL_PARAM_HARMONY_SLOT_15,
    PL_PARAM_HARMONY_SLOT_16,
    /* WP-87a: Multi-voice MIDI-Out & MPE-Out (Lower Zone). Appended at the end
     * (total 105); existing IDs/indices 0..102 unchanged. Default 0 (Pitch
     * Detect) keeps all existing presets, MIDI-Out tests, and audio baselines
     * 100 % bit-identical. */
    PL_PARAM_MIDI_OUT_MODE,
    PL_PARAM_MPE_OUT_BEND_RANGE,
    /* WP-87b: Incoming MPE / CLAP Note Expression mode (Auto, MPE 48/24/12 st).
     * Appended at the end (total 106); rows 1..105 remain byte-identical.
     * Default 0 (Auto) keeps all legacy MIDI paths bit-identical. */
    PL_PARAM_MPE_IN_MODE,
    PL_PARAM_COUNT
} PL_ParamId;

/* WP-87b: Incoming MPE mode choices (indices of PL_PARAM_MPE_IN_MODE). */
#define PL_MPE_IN_MODE_AUTO (0) /* CLAP native always on; MIDI MPE via MCM RPN 6 */
#define PL_MPE_IN_MODE_48ST (1) /* Force MPE Lower Zone Ch 2-16, +/-48 st bend */
#define PL_MPE_IN_MODE_24ST (2) /* Force MPE Lower Zone Ch 2-16, +/-24 st bend */
#define PL_MPE_IN_MODE_12ST (3) /* Force MPE Lower Zone Ch 2-16, +/-12 st bend */

/* WP-116: Slots 1..8 and 9..16 are NOT contiguous in PL_ParamId. Always map
 * slotIndex 0..15 through this helper instead of `PL_PARAM_HARMONY_SLOT_1 + k`. */
static inline PL_ParamId pl_params_harmony_slot_id(int slotIndex)
{
    return (slotIndex < 8)
        ? (PL_ParamId)(PL_PARAM_HARMONY_SLOT_1 + slotIndex)
        : (PL_ParamId)(PL_PARAM_HARMONY_SLOT_9 + (slotIndex - 8));
}

/* WP-99: Fixed-Stack-Grenzen. "Off" ist bewusst -25 (ein Wert ausserhalb des
 * musikalischen Bereichs -24..+24), damit jeder Slot-Wert ohne Zusatzfeld
 * zwischen "still" und "klingt" unterscheidbar bleibt. */
#define PL_STACK_MAX_SLOTS    ( 8 )
#define PL_STACK_SLOT_OFF     ( -25 )
#define PL_STACK_SLOT_MIN_ST  ( -24 )
#define PL_STACK_SLOT_MAX_ST  ( 24 )

/*
 * Primaeres Zielmodul eines Parameters. Viele Parameter wirken in mehrere
 * Module; hier steht jeweils das fuehrende Ziel (fuer Routing-/Doku-Zwecke).
 * PL_TARGET_UNKNOWN ist der Fehlerwert fuer ungueltige IDs.
 */
typedef enum {
    PL_TARGET_UNKNOWN = 0,
    PL_TARGET_ENGINE,          /* Codec-/Pitch-Engine (hPS) */
    PL_TARGET_POLY_ENGINE,     /* Poly-Swap-Engine */
    PL_TARGET_DETECTOR,        /* Tonhoehen-Analyse (Haupt-/Referenzdetektor) */
    PL_TARGET_CODEC,           /* Codec-Konfiguration (FFT/Oversampling) */
    PL_TARGET_REFERENCE_TRACK, /* input_2-Referenz-Tracker */
    PL_TARGET_FACTOR_RESOLVER, /* MIDI-/Faktor-Aufloesung */
    PL_TARGET_GATE,            /* Output-Gate */
    PL_TARGET_CARRIER,         /* reserviert, aktuell unbenutzt (frueher Carrier-Level) */
    PL_TARGET_MIDI_OUT,        /* MIDI-Out */
    PL_TARGET_UI_ONLY          /* nur Anzeige, kein DSP-Ziel */
} PL_ParamTarget;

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
 *  - structural  : PL_ParamStructural (14. Feld; Append-only, damit
 *                  positional parsende Tools/Contract-Tests stabil bleiben).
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
    int                structural;
} PL_ParamDesc;

/* Anzahl der Parameter. */
int pl_params_count(void);

/* Deskriptor am Index (0 .. pl_params_count()-1) oder NULL. */
const PL_ParamDesc* pl_params_at(int index);

/* Deskriptor zur ID oder NULL. */
const PL_ParamDesc* pl_params_find(const char* id);

/* Index zur ID oder -1. */
int pl_params_index_of(const char* id);

/* Enum-ID zu einem Tabellenindex (PL_PARAM_COUNT bei ungueltigem Index). */
PL_ParamId pl_params_id_at(int index);

/* Primaeres Zielmodul des Parameters (PL_TARGET_UNKNOWN bei ungueltiger ID). */
PL_ParamTarget pl_params_target(PL_ParamId id);

/* Audit E / P1.8b: 1, wenn der Parameter strukturell wirkt. Bedingte
 * Parameter (detectorSyncMs) wirken nur im Manual-Sync-Modus (mode == 2,
 * PL_POLY_SYNC_MANUAL). Ungueltige IDs liefern 0. */
int pl_params_is_structural(PL_ParamId id, int detectorSyncMode);

/*
 * Label-/Choice-API (WP-21).
 *
 * Damit Editor, Host-Adapter und Doku-Strings aus dem Deskriptor beziehen
 * koennen, statt sie zu duplizieren.
 *
 *  - pl_params_label(id)            : Anzeigename oder NULL bei ungueltiger ID.
 *  - pl_params_choice_label(id, i)  : Choice-String am Index i oder NULL bei
 *                                     ungueltiger ID oder Index ausserhalb
 *                                     0 .. nChoices-1 (auch fuer Nicht-Choice).
 *  - pl_params_choice_label_by_id() : wie pl_params_choice_label, aber per
 *                                     ID-String (der Editor kennt Strings).
 */
const char* pl_params_label(PL_ParamId id);
const char* pl_params_choice_label(PL_ParamId id, int index);
const char* pl_params_choice_label_by_id(const char* id, int index);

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
