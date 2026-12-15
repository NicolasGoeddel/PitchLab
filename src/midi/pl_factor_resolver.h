/*
 * PitchLab - MIDI-In / FactorResolver (Meilenstein P5, monophon)
 *
 * Leitet aus eingehenden MIDI-Events einen monophonen Ziel-Pitch-Faktor ab.
 * Reines C ohne JUCE/SAF. Es wird weder allokiert noch geloggt; der gesamte
 * Zustand liegt im Handle. Der Ziel-Faktor wird NICHT hier geglaettet -
 * die Glaettung uebernimmt die bestehende Engine-Smoothing-API
 * (pitch_shifter_setPitchShiftFactor / pitch_shifter_setSmoothingTimeMs).
 *
 * Hinweis zur Sample-Genauigkeit: Diese Datei verarbeitet einzelne Events
 * mit ihrem Offset. Die Block-Aufteilung und das Setzen des Faktor-Ziels an
 * der richtigen Sample-Position erfolgt im PluginProcessor (processBlock).
 *
 * WP-32b (Option B, blockgranulare Konfiguration):
 *   Die Resolver-KONFIGURATION (source, reference, a4, bendRange,
 *   fixedReferenceNote, freeFactor) wird im Audio-Thread GENAU EINMAL pro
 *   Block aus dem PL_ParamBlock aufgeloest (pl_factor_resolver_resolve_block).
 *   Aenderungen an diesen Parametern wirken daher bis zu einen Block spaeter
 *   (5,3 ms bei 256 Samples @ 48 kHz). Noten (Note-On/Off/Bend/Sustain) und
 *   die Detektion (setDetectedF0) bleiben SAMPLE-GENAU: sie laufen weiterhin
 *   ueber handleEvent()/setDetectedF0() direkt im Audio-Thread.
 *
 *   Die `pl_factor_resolver_set*()`-Setter sind NUR noch fuer den
 *   einstraengigen Aufbau (Tests, prepare) gedacht. Der Audio-Thread der
 *   Instanz ruft sie nicht mehr auf; dort wird ausschliesslich
 *   resolve_block() verwendet. So schreibt kein Setter mehr in Felder, die
 *   der Audio-Thread gleichzeitig liest.
 */

#ifndef PL_FACTOR_RESOLVER_H_INCLUDED
#define PL_FACTOR_RESOLVER_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Faktor-Grenzen (identisch zu Codec/Engine, -2 .. +4 Oktaven). */
#define PL_FACTOR_MIN ( 0.125f )
#define PL_FACTOR_MAX ( 16.0f )

/* pitchSource
 *
 * Die Zahlenwerte entsprechen den Choice-Indizes der Parameterliste:
 *   0 FREE          : nur der pitchSemitones-Regler wirkt (Default)
 *   1 REFERENCE     : Ziel-Faktor = f0(input_2)/f0(input_1), kein MIDI noetig;
 *                     der Ausgang bleibt hoerbar (input_1 wird verarbeitet)
 *   2 MIDI_MONO     : gespielte Note bestimmt den Faktor (monophon)
 *   3 MIDI_POLY     : Harmonisierung bis 16 Stimmen
 *   4 HARMONY_SCALE : diatonischer Skalen-Harmonizer aus der erkannten
 *                     Eingangstonhoehe (WP-81a), audio-getrieben wie FREE
 *   5 HARMONY_CHORD : akkordbewusster Harmonizer (WP-81b); das MIDI-Gitter
 *                     kommt aus pl_chord_detect, die Stimmen bilden echte
 *                     Akkordtoene um die gesungene Melodie
 *   6 FIXED_STACK   : WP-99. Freier Stimmenstapel mit festen Halbton-Offsets,
 *                     audio-getrieben wie FREE und unabhaengig von jeder
 *                     Tonhoehenerkennung (0 ms Detector-Sync, auch in Auto).
 *                     Die Offsets kommen aus den stackSlot1..8-Parametern.
 *
 * Hinweis: REFERENCE liegt bewusst auf Index 1 (UI-Reihenfolge
 * FREE / Input 2 / MIDI_MONO / MIDI_POLY). Alte States werden in
 * setStateInformation() per pl_migrate_legacy_state() umgeschrieben. */
typedef enum {
    PL_SRC_FREE           = 0,
    PL_SRC_REFERENCE      = 1,
    PL_SRC_MIDI_MONO      = 2,
    PL_SRC_MIDI_POLY      = 3,
    PL_SRC_HARMONY_SCALE  = 4,
    PL_SRC_HARMONY_CHORD  = 5,
    PL_SRC_FIXED_STACK    = 6
} PL_PitchSource;

/* pitchReference (neue, selbsterklaerende Semantik).
 *
 * Die Zahlenwerte entsprechen den Choice-Indizes der Parameterliste:
 *   0 Snap to Note : Hard-Tune auf die gespielte MIDI-Note (Intonation weg)
 *   1 Follow Input : Intervall relativ zum naechsten Notenraster von
 *                    input_1 -> Eingangs-Intonation bleibt erhalten
 *   2 Fixed A4     : absolut gegen eine feste A4-Referenz
 *
 * "Follow Reference" ist entfallen: die Audio-Referenz ist jetzt ein eigener
 * pitchSource-Modus (REFERENCE), weil sie keine MIDI-Note benoetigt.
 *
 * Migration alter States: siehe pl_migrate_legacy_state(). */
typedef enum {
    PL_REF_SNAP_TO_NOTE = 0,
    PL_REF_FOLLOW_INPUT = 1,
    PL_REF_FIXED_A4     = 2
} PL_PitchReference;

/* Legacy-Indizes der alten State-Schemata (nur fuer die Migration). */
#define PL_REF_LEGACY_ABSOLUTE        ( 0 )
#define PL_REF_LEGACY_RELATIVE_INPUT  ( 1 )
#define PL_REF_LEGACY_FIXED_A4        ( 2 )   /* altes 3er-Schema */
#define PL_REF_LEGACY_FOLLOW_REFERENCE ( 2 )  /* Follow Reference im Schema 2 */

/* Bildet einen alten pitchReference-Index (3er-Schema) auf die neue
 * Referenz-Semantik ab:
 *   0 (ABSOLUTE)       -> PL_REF_SNAP_TO_NOTE
 *   1 (RELATIVE_INPUT) -> PL_REF_FOLLOW_INPUT
 *   2 (FIXED_A4)       -> PL_REF_FIXED_A4
 * Unbekannte Werte werden auf PL_REF_SNAP_TO_NOTE abgebildet. */
int pl_reference_migrate_legacy(int legacyIndex);

/* Migriert einen gespeicherten (pitchSource, pitchReference)-Zustand auf die
 * neue Semantik. legacySchema < 2 = altes 3er-Referenzschema, >= 2 = Schema
 * mit "Follow Reference" (Choice-Index 2). Ein gespeicherter Wert
 * pitchReference = Follow Reference (in beliebigem pitchSource) wird zu
 * pitchSource = REFERENCE; alle anderen Kombinationen behalten ihre
 * inhaltliche Bedeutung (nur die Indizes werden umnummeriert). */
void pl_migrate_legacy_state(int legacySchema,
                             int oldSource, int oldReference,
                             int* newSource, int* newReference);

/* 1 = pitchReference ist in diesem pitchSource wirksam, 0 = wirkungslos
 * (FREE und REFERENCE). Die UI graut den Regler entsprechend aus. */
int pl_pitch_reference_applicable(int source);

/* Lesbarer Name (Diagnose/Doku): "Snap to Note", ... */
const char* pl_reference_name(int reference);

/* Event-Typen fuer die interne Weiterverarbeitung. */
typedef enum {
    PL_MIDIIN_NOTE_ON          = 1,
    PL_MIDIIN_NOTE_OFF         = 2,
    PL_MIDIIN_ALL_NOTES_OFF    = 3,
    PL_MIDIIN_PITCH_BEND       = 4,
    PL_MIDIIN_SUSTAIN          = 5,   /* CC64: value >= 64 = an */
    PL_MIDIIN_MOD_WHEEL        = 6,   /* CC1: value = 0..127 */
    PL_MIDIIN_CHANNEL_PRESSURE = 7,   /* Channel Aftertouch: value = 0..127 */
    PL_MIDIIN_POLY_AFTERTOUCH  = 8,   /* Poly Key Pressure: note = 0..127, value = 0..127 */
    /* WP-114: generischer Control Change 0..119 (note = CC-Nummer,
     * value = CC-Wert 0..127), z. B. fuer den optionalen Freeze-MIDI-CC. */
    PL_MIDIIN_CC               = 9
} PL_MidiInType;

typedef struct {
    int sampleOffset;  /* Offset im Host-Block [0..nSamples-1] */
    int type;          /* PL_MidiInType */
    int channel;       /* 1..16 (monophon: alle Kanaele zusammengefuehrt) */
    int note;          /* 0..127 bei Note-On/Off */
    int velocity;      /* Note-On */
    int value;         /* Pitch-Bend 0..16383 bzw. CC-Wert 0..127 */
} PL_MidiInEvent;

typedef struct PL_FactorResolver PL_FactorResolver;

PL_FactorResolver* pl_factor_resolver_create(void);
void pl_factor_resolver_destroy(PL_FactorResolver** r);
void pl_factor_resolver_reset(PL_FactorResolver* r);

/* Konfiguration fuer den einstraengigen Aufbau (Tests/prepare).
 *
 * WICHTIG (WP-32b): Diese Setter loesen den Ziel-Faktor NICHT fuer den
 * Audio-Betrieb auf. Im laufenden Plugin wird die Konfiguration
 * ausschliesslich ueber pl_factor_resolver_resolve_block() (Audio-Thread,
 * einmal pro Block) gesetzt. Die Setter bleiben fuer Unit-Tests und den
 * Aufbau erhalten und duerfen nur dann benutzt werden, wenn kein
 * Audio-Thread parallel laeuft. */
void pl_factor_resolver_setSource(PL_FactorResolver* r, int source);
void pl_factor_resolver_setReference(PL_FactorResolver* r, int reference);
void pl_factor_resolver_setA4(PL_FactorResolver* r, float a4Hz);
void pl_factor_resolver_setBendRange(PL_FactorResolver* r, int semitones);
void pl_factor_resolver_setFreeFactor(PL_FactorResolver* r, float factor);

/* WP-32b: loest die Resolver-Konfiguration fuer den laufenden Block auf.
 *
 * AUSSCHLIESSLICH vom Audio-Thread aufzurufen, GENAU EINMAL pro Block, mit
 * den Werten aus dem PL_ParamBlock. Alle uebergebenen Werte werden wie in den
 * Settern validiert/geklemmt und in den Audio-Thread-Zustand uebernommen;
 * anschliessend wird der Ziel-Faktor aus diesem Zustand neu berechnet.
 *
 *   source             : PL_PitchSource
 *   reference          : PL_PitchReference
 *   a4Hz               : Referenztonhoehe (300..600 Hz, sonst 440)
 *   bendRange          : Halbtoene fuer vollen Bend (1..24, informativ)
 *   fixedReferenceNote : Referenz-Note Fix-Modus (0..127)
 *   freeFactor         : FREE-Ziel (bereits semitones->Faktor umgerechnet)
 *
 * Wirkung der Konfigurationsaenderungen: spaetestens im naechsten Block.
 * Noten-/Detektionszustand bleibt davon unberuehrt (sample-genau). */
void pl_factor_resolver_resolve_block(PL_FactorResolver* r,
                                      int source, int reference,
                                      float a4Hz, int bendRange,
                                      int fixedReferenceNote, float freeFactor);

/* Referenz-Note des Fixed-Modus (MIDI-Note 0..127, Default 69 = A4).
 * Wirkt NUR im Modus Fixed A4: factor = (440/a4) * 2^((note+bend-ref)/12).
 * Mit Default 69 identisch zum bisherigen "Fixed A4". */
void pl_factor_resolver_setFixedReferenceNote(PL_FactorResolver* r, int note);

/* Halbton -> Engine-Faktor: 2^(semitones/12), begrenzt auf 0.25..4.0
 * (= exakt -24..+24 Halbtoene). Reines C, ohne JUCE/SAF. */
float pl_semitones_to_factor(float semitones);

/* Wendet einen globalen Halbton-Offset auf einen bestehenden Faktor an:
 * factor * 2^(semitones/12), begrenzt auf 0.25..4.0. */
float pl_factor_apply_semitones_offset(float factor, float semitones);

/* Aktualisiert die erkannte Eingangs-f0 (aus pl_pitch_detect).
 * voiced = 1 nur bei gueltiger, gegateter Detection. Ohne gueltige f0 wird
 * bei Follow Input / Snap to Note der letzte gueltige Faktor gehalten
 * (kein Sprung auf 1.0). */
void pl_factor_resolver_setDetectedF0(PL_FactorResolver* r, float f0, int voiced);

/* Meldet den Referenz-Faktor f0(input_2)/f0(input_1) aus pl_reference_track.
 * everValid = 1, sobald seit dem letzten Reset mindestens einmal eine gueltige
 * Referenz vorlag. Im Modus REFERENCE wird dieser Faktor verwendet (Hold
 * inklusive); ohne je gueltige Referenz gilt der Neutralwert 1.0. */
void pl_factor_resolver_setReferenceFactor(PL_FactorResolver* r,
                                           float factor, int everValid);

/* Wendet ein einzelnes MIDI-Event an und aktualisiert den Ziel-Faktor. */
void pl_factor_resolver_handleEvent(PL_FactorResolver* r, const PL_MidiInEvent* ev);

/* Aktueller Ziel-Faktor (nach Clamp auf 0.25..4.0). */
float pl_factor_resolver_getTargetFactor(const PL_FactorResolver* r);

/* UI/Diagnose: aktuell gespielte Note (-1 = keine). */
int pl_factor_resolver_getActiveNote(const PL_FactorResolver* r);

/* UI/Diagnose: aktiver Modus. */
int pl_factor_resolver_getSource(const PL_FactorResolver* r);

#ifdef __cplusplus
}
#endif

#endif /* PL_FACTOR_RESOLVER_H_INCLUDED */
