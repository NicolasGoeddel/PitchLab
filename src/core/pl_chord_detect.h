/*
 * PitchLab - Live-MIDI-Akkorderkennung (Paket WP-81b), reines C11.
 *
 * Der Detektor sammelt eingehende Note-On/Off- und CC64-Sustain-Events in
 * einem kurzen 20-ms-Fenster, damit gestaffelt gegriffene Akkorde nicht als
 * Einzelnoten oder Zwei-Klang-Zwischenstaende erkannt werden. Das Ergebnis
 * ist ein 12-Bit-Pitch-Class-Gitter, das direkt in pl_harmony.c als
 * Akkord-Gitter (isChordGrid) weiterverwendet wird.
 *
 * Keine Allokation, kein Lock, kein Log. Der gesamte Zustand liegt im
 * Aufrufer (PL_ChordDetect). Die Formatierungsfunktionen sind fuer den
 * Message-/UI-Thread gedacht (keine Audio-Thread-Verwendung).
 */
#ifndef PL_CHORD_DETECT_H_INCLUDED
#define PL_CHORD_DETECT_H_INCLUDED

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PL_CHORD_NONE = 0,
    PL_CHORD_NOTE,       /* Einzelnote, z. B. "C" */
    PL_CHORD_5,          /* {0, 7}            -> "5" */
    PL_CHORD_MAJ,        /* {0, 4, 7}         -> "" */
    PL_CHORD_MIN,        /* {0, 3, 7}         -> "m" */
    PL_CHORD_SUS2,       /* {0, 2, 7}         -> "sus2" */
    PL_CHORD_SUS4,       /* {0, 5, 7}         -> "sus4" */
    PL_CHORD_DIM,        /* {0, 3, 6}         -> "dim" */
    PL_CHORD_AUG,        /* {0, 4, 8}         -> "aug" */
    PL_CHORD_6,          /* {0, 4, 7, 9}      -> "6" */
    PL_CHORD_MIN6,       /* {0, 3, 7, 9}      -> "m6" */
    PL_CHORD_MAJ7,       /* {0, 4, 7, 11}     -> "maj7" */
    PL_CHORD_DOM7,       /* {0, 4, 7, 10}     -> "7" */
    PL_CHORD_MIN7,       /* {0, 3, 7, 10}     -> "m7" */
    PL_CHORD_MINMAJ7,    /* {0, 3, 7, 11}     -> "mMaj7" */
    PL_CHORD_MIN7B5,     /* {0, 3, 6, 10}     -> "m7b5" */
    PL_CHORD_DIM7,       /* {0, 3, 6, 9}      -> "dim7" */
    PL_CHORD_7B5,        /* {0, 4, 6, 10}     -> "7b5" */
    PL_CHORD_7SHARP5,    /* {0, 4, 8, 10}     -> "7#5" */
    PL_CHORD_7SUS4,      /* {0, 5, 7, 10}     -> "7sus4" */
    PL_CHORD_ADD9,       /* {0, 2, 4, 7}      -> "add9" */
    PL_CHORD_MINADD9,    /* {0, 2, 3, 7}      -> "m(add9)" */
    PL_CHORD_9,          /* {0, 2, 4, 7, 10}  -> "9" */
    PL_CHORD_MAJ9,       /* {0, 2, 4, 7, 11}  -> "maj9" */
    PL_CHORD_MIN9,       /* {0, 2, 3, 7, 10}  -> "m9" */
    PL_CHORD_CUSTOM      /* beliebiger Cluster -> exakte gespielte pcMask */
} PL_ChordQuality;

typedef struct {
    int             valid;      /* 1, wenn ein aktiver/gehaltener Akkord existiert */
    int             held;       /* 1, wenn Chord Hold ihn nach dem Loslassen haelt */
    int             rootPc;     /* 0..11 (-1 = ungueltig) */
    int             bassPc;     /* 0..11 tiefste gespielte Pitch-Class (-1 = aus) */
    PL_ChordQuality quality;
    uint16_t        pcMask;     /* 12-Bit-Pitch-Class-Maske des Akkords */
    int             explicitBass; /* WP-102: 1 = Slash-Akkord (bassPc != rootPc)
                                   * oder abgesetzter Tiefbass (>= 12 HT unter
                                   * dem naechsten gespielten Ton). */
} PL_ChordInfo;

/* WP-102: Entprell-Zustand des Akkorddetektors. */
typedef enum {
    PL_CHORD_STATE_IDLE = 0,
    PL_CHORD_STATE_SETTLING,
    PL_CHORD_STATE_COMMITTED,
    PL_CHORD_STATE_RELEASE_HOLD
} PL_ChordDebounceState;

typedef struct {
    uint8_t      keyDown[128];
    uint8_t      sustained[128];
    int          sustainPedal;
    int          pending;          /* 1, solange das Sammelfenster laeuft */
    float        collectMs;        /* Altfeld (Kompatibilitaet, ungenutzt) */
    float        sinceLastNoteMs;  /* Altfeld (Kompatibilitaet, ungenutzt) */
    PL_ChordInfo committed;        /* aktuell aktiver/gehaltener Akkord */

    /* WP-102: MIDI-Debouncer & Overlap-Filter. */
    PL_ChordDebounceState state;
    double       nowMs;            /* aufsummierte Blockzeit (dtMs) */
    uint8_t      inPrevCommitted[128]; /* Mitglieder des letzten Commits */
    uint8_t      suppressedOld[128];   /* unterdrueckte Ueberlapp-Altnoten */
    double       pressMs[128];         /* Note-On-Zeit je Taste */
    double       burstStartMs;         /* Beginn des aktuellen Sammelbursts */
    double       settleDeadlineMs;
    double       releaseDeadlineMs;
    double       overlapRecheckMs;     /* < 0.0 = inaktiv */
    int          dirtyRelease;         /* Release-Auswertung ausstehend */
} PL_ChordDetect;

void pl_chord_detect_init(PL_ChordDetect* cd);
void pl_chord_detect_reset(PL_ChordDetect* cd);
/* Clears live physical key/sustain/collection state (e.g. on host
 * deactivate/activate after a latency change) while preserving a
 * committed chord when holdEnabled != 0 (marking it as held = 1). */
void pl_chord_detect_reset_keep_held(PL_ChordDetect* cd, int holdEnabled);
void pl_chord_detect_note_on(PL_ChordDetect* cd, int note);
void pl_chord_detect_note_off(PL_ChordDetect* cd, int note);
void pl_chord_detect_sustain(PL_ChordDetect* cd, int down);
void pl_chord_detect_tick(PL_ChordDetect* cd, float dtMs, int holdEnabled,
                          PL_ChordInfo* out);

/* Schreibt das Akkordsymbol (z. B. "Cm", "E7b5", "C/E") nach out. */
void pl_chord_format_name(const PL_ChordInfo* info, char* out, int outCap);

/* Schreibt die Akkordtoene ab dem Grundton (z. B. "E . G# . Bb . D"). */
void pl_chord_format_notes(uint16_t pcMask, int rootPc, char* out, int outCap);

#ifdef __cplusplus
}
#endif

#endif /* PL_CHORD_DETECT_H_INCLUDED */
