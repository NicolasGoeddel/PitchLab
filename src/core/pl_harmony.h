/*
 * PitchLab - diatonisches Harmonie-Modul (Paket WP-81a).
 *
 * Reines C11, keine Host-/JUCE-/DPF-Abhaengigkeit. Der Kern ist bewusst
 * generisch ueber ein 12-Bit-Pitch-Class-Gitter (`gridMask`) gehalten, damit
 * WP-81b spaeter erkannte MIDI-Akkorde in exakt dieselbe Stimmen-/Voicing-
 * Logik einspeisen kann.
 *
 * Keine Allokation, kein Lock, kein Log. Der Zustand liegt vollstaendig im
 * Aufrufer (`PL_HarmonyState`).
 */
#ifndef PL_HARMONY_H_INCLUDED
#define PL_HARMONY_H_INCLUDED

#include <stdint.h>

#include "pl_voice_pool.h"   /* PL_MAX_VOICES */

#ifdef __cplusplus
extern "C" {
#endif

/* 12 Musiktheorie-Skalen. Reihenfolge = Choice-Index des Parameters
 * `harmonyScale`; die Indizes duerfen nicht umsortiert werden. */
typedef enum {
    PL_HSCALE_MAJOR = 0,
    PL_HSCALE_NATURAL_MINOR,
    PL_HSCALE_HARMONIC_MINOR,
    PL_HSCALE_MELODIC_MINOR,
    PL_HSCALE_DORIAN,
    PL_HSCALE_PHRYGIAN,
    PL_HSCALE_LYDIAN,
    PL_HSCALE_MIXOLYDIAN,
    PL_HSCALE_LOCRIAN,
    PL_HSCALE_MAJOR_PENTATONIC,
    PL_HSCALE_MINOR_PENTATONIC,
    PL_HSCALE_BLUES,
    PL_HSCALE_COUNT
} PL_HarmonyScale;

/* Maximale Anzahl frei belegbarer Custom-Choir-Slots (WP-116: 16, passend
 * zu PL_MAX_VOICES; WP-81d hatte 8). */
#define PL_HARMONY_MAX_CUSTOM_SLOTS 16

/* Musikalische Voicings. Reihenfolge = Choice-Index `harmonyVoicing`.
 * Die Indizes 0..9 sind der Bestandsvertrag (WP-81a/81b) und bleiben
 * unveraendert; 10..15 sind die Choir-Voicings aus WP-81c, 16 ist der
 * achtstimmige Grosschor aus WP-81d. */
typedef enum {
    PL_HVOICE_THIRD_ABOVE = 0,
    PL_HVOICE_THIRD_BELOW,
    PL_HVOICE_FIFTH,
    PL_HVOICE_OCTAVE_BASS,
    PL_HVOICE_THIRD_AND_FIFTH,
    PL_HVOICE_TRIAD_CLOSE,
    PL_HVOICE_TRIAD_BASS,
    PL_HVOICE_TRIAD_OPEN,
    PL_HVOICE_FOUR_PART,
    PL_HVOICE_CLUSTER,
    PL_HVOICE_SATB_CHOIR = 10,
    PL_HVOICE_THREE_TENORS,
    PL_HVOICE_THREE_ALTOS,
    PL_HVOICE_GOSPEL_SATB,
    PL_HVOICE_BASS_CLOSE,
    PL_HVOICE_CUSTOM_CHOIR,
    PL_HVOICE_BIG_CHOIR_8V = 16,
    PL_HVOICE_COUNT
} PL_HarmonyVoicing;

/* Stimmfach eines Custom-Choir-Slots. Reihenfolge = Choice-Index der
 * Parameter `harmonySlot1..16`; die Indizes sind Vertrag. */
typedef enum {
    PL_HSLOT_OFF = 0,
    PL_HSLOT_BASS,
    PL_HSLOT_BARITONE,
    PL_HSLOT_TENOR,
    PL_HSLOT_ALTO,
    PL_HSLOT_SOPRANO,
    PL_HSLOT_FOLLOW_LOW_3RD,
    PL_HSLOT_FOLLOW_HIGH_3RD,
    PL_HSLOT_FOLLOW_HIGH_5TH,
    PL_HSLOT_COUNT
} PL_HarmonySlotType;

/* Feste Rollen-Slots. Das Voicing legt je Slot Note und Rolle fest; ein
 * Moduswechsel kann damit keine Stimme "umhaengen". Bestehende Werte
 * bleiben unveraendert, die Stimmfaecher (WP-81c) kommen am Ende dazu. */
typedef enum {
    PL_HROLE_NONE = 0,
    PL_HROLE_BASS,
    PL_HROLE_LOW_6TH,
    PL_HROLE_LOW_3RD,
    PL_HROLE_LOW_2ND,
    PL_HROLE_HIGH_2ND,
    PL_HROLE_HIGH_3RD,
    PL_HROLE_HIGH_5TH,
    PL_HROLE_HIGH_7TH,
    PL_HROLE_OCTAVE_UP,
    PL_HROLE_BARITONE,
    PL_HROLE_TENOR,
    PL_HROLE_ALTO,
    PL_HROLE_SOPRANO
} PL_HarmonyRole;

typedef struct {
    int   lockedMidi;     /* quantisierte Eingangsnote mit Hysterese (-1 = keine) */
    int   initialized;    /* 1, sobald lockedMidi einmal gesetzt wurde */
    int   candMidi;       /* Kandidat fuer einen Notenwechsel (-1 = keiner) */
    float candHoldMs;     /* Zeit, die der Kandidat stabil anliegt (ms) */
    float unvoicedMs;     /* ununterbrochene stimmlose Zeit (Silbenpause) */
    int   onsetPending;   /* 1 direkt nach einer Pause (> 40 ms stimmlos) */
    /* WP-92b: 1, sobald eine stimmlose Pause > 150 ms erkannt wurde. Im
     * Modus `Legato` snappt der naechste Commit dann sofort (wie das
     * Loslassen aller MIDI-Tasten); `Always` ignoriert das Flag. */
    int   snapAfterPause;
    /* WP-100c: Zeit (ms) ohne gueltigen MIDI-Akkord. Im MIDI-Chord-Modus mit
     * Chord Hold = Off zaehlt diese Akkord-Pause wie eine Stimmpause: sobald
     * sie das Portamento-Legato-Fenster ueberschreitet, snappt der naechste
     * Akkord (snapAfterPause = 1). */
    float chordGapMs;
    /* WP-81c: letzte Zielnote je Slot fuer Minimum-Motion-Voice-Leading
     * (-1 = noch keine Note). Keine dynamische Allokation. */
    int   prevVoiceMidi[PL_MAX_VOICES];
    /* WP-81c: 1-Pol-Tiefpass der Stimmabweichung fuer Pitch Pull
     * (in Halbtoenen; 0 = eingerastet). */
    float slowDrift;
    /* WP-81e: geglaettete ZIELNOTE je Slot (-1 = noch keine Note). Der
     * Glide laeuft auf dieser Zieltonhoehe, NICHT auf dem Faktor: dadurch
     * folgt der Faktor in jedem Block der LIVE-Eingangshoehe (kein Zacken bei
     * Melodiespruengen), waehrend der Uebergang zwischen zwei Chornoten
     * weiter klickfrei gleitet. WP-92b: Dauer = `cfg->glideMs`; 0 ms oder
     * `Portamento = Off` snappt die Zieltonhoehe sofort. */
    float smoothTargetMidi[PL_MAX_VOICES];
    /* WP-91: geglaettete gerastete Bezugsnote (-1 = noch keine Note). Sie
     * laeuft mit exakt derselben Zeitkonstante wie smoothTargetMidi, damit
     * `inputMidiF - smoothLockedMidi` bei einem Skalenschritt nicht hart
     * springt. Dadurch entfaellt der Rueckwaerts-Schlenker an Tonstufen-
     * Grenzen im Scale-Modus bei Pitch Snap < 100 %. */
    float smoothLockedMidi;
    /* WP-117: Pitch-Slope-Tracking (df0/dt in Cent/ms) und Onset-Lande-Timer
     * fuer direktes Scale-Tracking (im MIDI-Chord-Modus ungenutzt). */
    float    onsetAgeMs;
    float    prevInputMidi;
    int      hasPrevInput;
    float    slopeCtMs;
    /* WP-117: Geglaettetes diatonisches Intervall (targetMidi - locked) je
     * Slot fuer kontinuierliches relatives Scale-Tracking (Pitch Snap < 100 %).
     * Eigenes Gueltigkeitsflag, weil musikalische Intervalle negativ sein
     * koennen (z. B. -3, -12). */
    float    smoothInterval[PL_MAX_VOICES];
    uint8_t  smoothIntervalValid[PL_MAX_VOICES];
    /* WP-82b: Gitter/Bass des zuletzt aufgeloesten Akkords. Ein Wechsel
     * (anderer Akkord) wird sofort umgesetzt. */
    uint16_t prevGridMask;
    int      prevBassPc;

    /* WP-102: Vibrato-/Schiefgesang-fester Lead-Anker fuer Choir-Voicings. */
    int      choirAnchorNote;       /* -1 = uninitialisiert */
    int      choirPrevAnchorUsed;   /* Anker beim letzten DP-Lauf (lead_step) */
    int      choirCandNote;         /* -1 = keiner */
    float    choirCandAgeMs;
    float    choirVibSmooth;        /* 100-ms-Tiefpass gegen 4..7 Hz Vibrato */
    float    choirLeadEma;          /* 6-s-Melodie-Zentrum fuer Choir Motion */
    int      choirAnchorInit;
    /* WP-102: Event-Trigger-Zustand - DP laeuft nur bei echter Aenderung. */
    int      dpHasSolved;
    uint16_t dpLastMask;
    int      dpLastRootPc;
    int      dpLastBassPc;
    int      dpLastExplicitBass;
    int      dpLastVoicing;
    uint8_t  dpLastCustomSlots[PL_HARMONY_MAX_CUSTOM_SLOTS];
    int      dpLastAvoidLead;
    float    dpLastMotionPct;
    int      dpLastMaxVoices;
} PL_HarmonyState;

/* Vollstaendige Aufloesungs-Konfiguration (WP-81c). Ersetzt die verstreuten
 * Einzelargumente und traegt die neuen Choir-Regler blocklokal. */
typedef struct {
    uint16_t          gridMask;       /* 12-Bit-Skala oder Akkord */
    int               rootPc;         /* 0..11 */
    int               bassPc;         /* 0..11 oder -1 */
    int               isChordGrid;    /* 0 = Scale, 1 = MIDI Chord */
    PL_HarmonyVoicing voicing;
    uint8_t           customSlots[PL_HARMONY_MAX_CUSTOM_SLOTS];
    float             snapPct;        /* 0..100 % (0 = Follow, 100 = Snap) */
    float             pullSec;        /* 0 = Aus, sonst Zeitkonstante (s) */
    int               avoidLead;      /* 1 = gesungene Note meiden */
    /* WP-102: Akkord-Qualitaet (PL_ChordQuality) und expliziter Bass. Beide
     * optional; 0 = aus Maske/Grundton ableiten. */
    int               chordQuality;
    int               explicitBass;
    /* WP-92b: Nutzer-Glide in ms (0..3000). 0 = sofort snappen, auch in
     * Scale und MIDI Chord (kein internes Minimum mehr). */
    float             glideMs;
    /* WP-92b: 0 = Off (snap), 1 = Legato (Glide nur ohne Pause > 150 ms),
     * 2 = Always (immer gleiten). Werte entsprechen PL_PORTAMENTO_*. */
    int               portamentoMode;
    /* WP-81e: 0 = ruhiges Pad, 100 = Oberstimmen wandern mit der Melodie.
     * Der Bass bleibt immer in G1..D3 verankert. */
    float             motionPct;
    int               maxVoices;
} PL_HarmonyConfig;

typedef struct {
    int      nVoices;                    /* 0..PL_MAX_VOICES, auf maxVoices geklemmt */
    int      targetMidi[PL_MAX_VOICES];  /* quantisierte Zielnote je Slot */
    float    factor[PL_MAX_VOICES];      /* Pitch-Faktor je Slot */
    uint8_t  role[PL_MAX_VOICES];        /* PL_HarmonyRole je Slot */
    /* WP-81d: mittig verankerte Chor-Stereo-Position je Slot (-1..+1).
     * Einheit ist bewusst unskaliert; die Poly-Engine multipliziert mit
     * `Stereo Spread`. Bass steht mittig (bzw. eng +-0.15 bei zwei Baessen). */
    float    pan[PL_MAX_VOICES];
    uint16_t activeMask;                 /* benutztes 12-Bit-Gitter */
} PL_HarmonyResult;

/* Skalenmaske relativ zu C=0, rotiert um keyRoot. keyRoot wird auf 0..11
 * geklemmt, scale auf gueltige Indizes. Ergebnis ist nie 0. */
uint16_t pl_harmony_scale_mask(int keyRoot, PL_HarmonyScale scale);

/* Anzahl der festen Rollen-Slots eines Voicings (1..4). Fuer
 * PL_HVOICE_CUSTOM_CHOIR werden immer die vier konfigurierbaren Slots
 * gemeldet; die tatsaechlich aktiven Slots liefert die `_ex`-Variante. */
int pl_harmony_voicing_voice_count(PL_HarmonyVoicing voicing);

/* Wie pl_harmony_voicing_voice_count, aber fuer Custom Choir werden
 * PL_HSLOT_OFF-Slots uebersprungen. `customSlots` darf NULL sein. */
int pl_harmony_voicing_voice_count_ex(PL_HarmonyVoicing voicing,
                                      const uint8_t* customSlots);

void pl_harmony_init(PL_HarmonyState* st);
void pl_harmony_reset(PL_HarmonyState* st);

/* WP-100c: Im MIDI-Chord-Modus aufrufen, solange kein gueltiger Akkord
 * anliegt. Zaehlt die Akkord-Pause wie eine Stimmpause fuer Legato. */
void pl_harmony_notify_chord_gap(PL_HarmonyState* st, float dtMs,
                                 int portamentoMode);

/*
 * WP-81c: vollstaendige Aufloesung mit Register-Voice-Leading, Avoid Lead,
 * stufenlosem Pitch Snap und langsamem Pitch Pull.
 *
 * `cfg` darf nicht NULL sein. Fuer `st == NULL` wird ohne Zustand (und damit
 * ohne Pull-Gedaechtnis) gerechnet; das ist nur fuer Einzelaufrufe gedacht.
 */
void pl_harmony_resolve_ex(PL_HarmonyState* st,
                           float inputMidiF,
                           const PL_HarmonyConfig* cfg,
                           float dtMs,
                           int voiced,
                           PL_HarmonyResult* out);

/*
 * Zeitbewusste Variante von pl_harmony_resolve_grid (WP-81a Smooth-Fix).
 *
 *   dtMs          : Dauer des aktuellen Blocks in Millisekunden
 *   voiced        : 1 = tonaler Eingang, 0 = stimmlos (Konsonant/Pause)
 *
 * Entprellung: ein Notenwechsel wird erst nach ~28 ms stabiler neuer Note
 * uebernommen; direkt nach einer Silbenpause (> 40 ms stimmlos) gilt die
 * kuerzere Onset-Zeit von ~24 ms. Dadurch loesen kurze Ansatz-Ueberschwinger
 * (Scoops) keinen falschen Harmonieschritt mehr aus.
 *
 * WP-81e: Die Entprellung haelt AUSSCHLIESSLICH die Zielnoten
 * (`targetMidi[]`, Rollen, Pans) zurueck. Bei `voiced == 1` und bereits
 * klingenden Stimmen werden die Faktoren (`factor[]`) in JEDEM Block gegen
 * die LIVE-Eingangshoehe neu gerechnet; der Glide (WP-92b: `cfg->glideMs`,
 * gesteuert durch `cfg->portamentoMode`) wirkt nur auf die Zieltonhoehe
 * (smoothTargetMidi), nie auf den Faktor. Ein Melodiesprung
 * erzeugt dadurch keinen Zacken, der Uebergang zwischen zwei Chornoten
 * bleibt klickfrei. Bei `voiced == 0` bleibt `*out` unveraendert.
 */
void pl_harmony_resolve_grid_dt(PL_HarmonyState* st,
                                float inputMidiF,
                                uint16_t gridMask,
                                int rootPc,
                                int bassPc,
                                PL_HarmonyVoicing voicing,
                                int quantizedTrack,
                                int maxVoices,
                                float dtMs,
                                int voiced,
                                PL_HarmonyResult* out);

/*
 * Akkord-Modus (WP-81b): identische Zeit-/Entprellungslogik wie
 * pl_harmony_resolve_grid_dt, aber das Gitter ist ein erkannter MIDI-Akkord.
 *
 *   - popcount(gridMask) >= 2: jeder Slot springt echte Akkordtoene ueber
 *     oder unter der gesungenen Note an (1 Schritt = naechster Akkordton).
 *     Ein Bass-Slot legt den Akkord-Bass (bassPc, sonst rootPc) 5..17
 *     Halbtoene unter die Melodie.
 *   - popcount(gridMask) == 1: Rueckfall auf Oktav-/Power-Intervalle, damit
 *     eine einzelne gehaltene MIDI-Note nie blockiert.
 *
 * Der Skalenmodus (pl_harmony_resolve_grid_dt) bleibt bit-identisch.
 */
void pl_harmony_resolve_chord_dt(PL_HarmonyState* st,
                                 float inputMidiF,
                                 uint16_t gridMask,
                                 int rootPc,
                                 int bassPc,
                                 PL_HarmonyVoicing voicing,
                                 int quantizedTrack,
                                 int maxVoices,
                                 float dtMs,
                                 int voiced,
                                 PL_HarmonyResult* out);

/*
 * Loest das Gitter in feste Rollen-Slots auf.
 *
 *   inputMidiF    : erkannte Eingangstonhoehe als Fraktonal-MIDI
 *   gridMask      : 12-Bit-Pitch-Class-Gitter (Skala oder spaeter Akkord)
 *   rootPc        : Grundton-Pitch-Class (0..11; im Skalenmodus der Key)
 *   bassPc        : Bass-Pitch-Class fuer spaetere Slash-Akkorde (-1 = aus)
 *   voicing       : PL_HarmonyVoicing
 *   quantizedTrack: 0 = Follow Vibrato, 1 = Snap to Note
 *   maxVoices     : harte Obergrenze der Slots
 *
 * Follow Vibrato rechnet den Faktor relativ zur quantisierten Note und haelt
 * damit Vibrato/Scoops der Saengerstimme. Snap to Note rechnet relativ zur
 * exakten Eingangshoehe und rastet jede Harmoniestimme auf gleichtemperierte
 * Noten.
 *
 * Diese Funktion ist ein duenner Wrapper (`dtMs = 100`, `voiced = 1`), damit
 * bestehende Einzelaufruf-Tests (H1..H5) unveraendert sofort rasten.
 */
void pl_harmony_resolve_grid(PL_HarmonyState* st,
                             float inputMidiF,
                             uint16_t gridMask,
                             int rootPc,
                             int bassPc,
                             PL_HarmonyVoicing voicing,
                             int quantizedTrack,
                             int maxVoices,
                             PL_HarmonyResult* out);

/* Kurzlabel einer Rolle, z. B. "Bass", "-3rd", "+3rd", "+5th". */
const char* pl_harmony_role_short(uint8_t role);

#ifdef __cplusplus
}
#endif

#endif /* PL_HARMONY_H_INCLUDED */
