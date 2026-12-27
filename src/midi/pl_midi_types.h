/*
 * PitchLab - gemeinsame MIDI-/Pitch-Source-Typen (P3.1)
 *
 * Reines C11, header-only. Enthaelt nur die aktiv genutzten Konstanten,
 * Typen und kleinen Faktor-Helfer. Keine Allokation, kein Host-Bezug.
 */

#ifndef PL_MIDI_TYPES_H_INCLUDED
#define PL_MIDI_TYPES_H_INCLUDED

#include <math.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Faktor-Grenzen (identisch zu Engine/Codec, -2 .. +4 Oktaven). */
#define PL_FACTOR_MIN ( 0.125f )
#define PL_FACTOR_MAX ( 16.0f )

/* pitchSource
 *
 * Die Zahlenwerte entsprechen den Choice-Indizes der Parameterliste:
 *   0 FREE          : nur der pitchSemitones-Regler wirkt (Default)
 *   1 REFERENCE     : Ziel-Faktor = f0(input_2)/f0(input_1), kein MIDI noetig
 *   2 MIDI_MONO     : gespielte Note bestimmt den Faktor (monophon)
 *   3 MIDI_POLY     : Harmonisierung bis 16 Stimmen
 *   4 HARMONY_SCALE : diatonischer Skalen-Harmonizer, audio-getrieben
 *   5 HARMONY_CHORD : akkordbewusster Harmonizer (MIDI-Gitter)
 *   6 FIXED_STACK   : freier Stimmenstapel mit festen Halbton-Offsets */
typedef enum {
    PL_SRC_FREE           = 0,
    PL_SRC_REFERENCE      = 1,
    PL_SRC_MIDI_MONO      = 2,
    PL_SRC_MIDI_POLY      = 3,
    PL_SRC_HARMONY_SCALE  = 4,
    PL_SRC_HARMONY_CHORD  = 5,
    PL_SRC_FIXED_STACK    = 6
} PL_PitchSource;

/* pitchReference (Choice-Indizes der Parameterliste, WP-118: 2-Wege-Wahl). */
typedef enum {
    PL_REF_SNAP_TO_NOTE = 0, /* Target Note (mit Pitch-Detection + Pitch Snap/Pull) */
    PL_REF_FIXED_A4     = 1  /* Fixed Root (ohne Detection, feste Grundnote) */
} PL_PitchReference;

/* Event-Typen fuer die interne Weiterverarbeitung. */
typedef enum {
    PL_MIDIIN_NOTE_ON          = 1,
    PL_MIDIIN_NOTE_OFF         = 2,
    PL_MIDIIN_ALL_NOTES_OFF    = 3,
    PL_MIDIIN_PITCH_BEND       = 4,
    PL_MIDIIN_SUSTAIN          = 5,   /* CC64: value >= 64 = an */
    PL_MIDIIN_MOD_WHEEL        = 6,   /* CC1: value = 0..127 */
    PL_MIDIIN_CHANNEL_PRESSURE = 7,   /* Channel Aftertouch: value = 0..127 */
    PL_MIDIIN_POLY_AFTERTOUCH  = 8,   /* Poly Key Pressure: note/value 0..127 */
    /* Generischer Control Change 0..119 (note = CC-Nummer, value = CC-Wert). */
    PL_MIDIIN_CC = 9,
    /* WP-87b: Per-voice native expressions & choke (CLAP / MPE). */
    PL_MIDIIN_NOTE_TUNING = 10, /* exprValue = semitones (exact float) */
    PL_MIDIIN_NOTE_PRESSURE = 11, /* exprValue = 0..1 per-voice pressure */
    PL_MIDIIN_NOTE_BRIGHTNESS = 12, /* exprValue = 0..1 (neutral in WP-87b) */
    PL_MIDIIN_NOTE_CHOKE = 13 /* immediate per-voice release */
} PL_MidiInType;

typedef struct {
    int sampleOffset;  /* Offset im Host-Block [0..nSamples-1] */
    int type;          /* PL_MidiInType */
    int channel;       /* 1..16 (monophon: alle Kanaele zusammengefuehrt) */
    int note;          /* 0..127 bei Note-On/Off */
    int velocity;      /* Note-On */
    int value;         /* Pitch-Bend 0..16383 bzw. CC-Wert 0..127 */
    /* WP-87b: appended at end so C zero-init `{}` stays 100 % compatible.
     *   noteId    : 0 = legacy/none, >0 = unique note token (CLAP note_id + 1).
     *   exprValue : exact float value for PL_MIDIIN_NOTE_TUNING (semitones)
     *               or PL_MIDIIN_NOTE_PRESSURE / BRIGHTNESS (0..1). */
    int32_t noteId;
    float exprValue;
} PL_MidiInEvent;

/* Analyse-Transport eines Audio-Blocks (WP-40).
 *
 * Die ersten neun Felder sind das Analyse-Ergebnis des Detektors. Die Felder
 * ab `refFactor` sind der zusaetzliche Transport fuer die blocklokale
 * Quellkonfiguration. Der Frame ist der einzige Kanal, ueber den diese Werte
 * zwischen den Stufen weitergereicht werden. */
typedef struct PL_AnalysisFrame {
    float f0;          /* akzeptierte/gelieferte Eingangs-f0 (Hz)            */
    float f0Fast;      /* schnell geglaettete f0 (Bend-Pfad), Hz             */
    float confidence;  /* 0..1                                               */
    float rms;         /* RMS des Analysefensters                            */
    float cents;       /* -50..+50 relativ zur naechsten Note                */
    int   voiced;      /* 1 = validierte Tonhoehe                            */
    int   midiNote;    /* detektierte Note 0..127 oder -1                    */
    int   produced;    /* 1 = in diesem Block wurde ein neuer Frame geliefert */
    int   framePos;    /* Host-Sample-Index des letzten Frames im Block      */

    float refFactor;   /* f0(input_2)/f0(input_1) aus pl_reference_track     */
    int   refEverValid;/* 1 = seit Reset mind. einmal gueltige Referenz      */
    int   playedNote;  /* aktive gespielte MIDI-Note (-1 = keine)            */
    int   reference;   /* PL_PitchReference (blocklokal)                     */
    float a4;          /* Referenztonhoehe in Hz (blocklokal)                */
    int   fixedReferenceNote; /* Referenz-Note Fixed A4 (blocklokal)         */
    unsigned blockIndex;      /* monoton, je Audio-Block um 1 erhoeht        */
} PL_AnalysisFrame;

/* Halbton -> Engine-Faktor: 2^(semitones/12), begrenzt auf 0.125..16.0.
 * Identisch zur frueheren Resolver-Implementierung. */
static inline float pl_semitones_to_factor(float semitones)
{
    double f;
    if (!isfinite(semitones))
        return 1.0f;
    f = pow(2.0, (double)semitones / 12.0);
    if (!isfinite((float)f))
        return 1.0f;
    if ((float)f < PL_FACTOR_MIN) return PL_FACTOR_MIN;
    if ((float)f > PL_FACTOR_MAX) return PL_FACTOR_MAX;
    return (float)f;
}

/* Wendet einen globalen Halbton-Offset auf einen bestehenden Faktor an:
 * factor * 2^(semitones/12), begrenzt auf 0.125..16.0. */
static inline float pl_factor_apply_semitones_offset(float factor,
                                                     float semitones)
{
    double f;
    if (!isfinite(factor) || factor <= 0.0f)
        factor = 1.0f;
    if (!isfinite(semitones)) {
        if (factor < PL_FACTOR_MIN) return PL_FACTOR_MIN;
        if (factor > PL_FACTOR_MAX) return PL_FACTOR_MAX;
        return factor;
    }
    f = (double)factor * pow(2.0, (double)semitones / 12.0);
    if (!isfinite((float)f))
        return 1.0f;
    if ((float)f < PL_FACTOR_MIN) return PL_FACTOR_MIN;
    if ((float)f > PL_FACTOR_MAX) return PL_FACTOR_MAX;
    return (float)f;
}

#ifdef __cplusplus
}
#endif

#endif /* PL_MIDI_TYPES_H_INCLUDED */
