/*
 * PitchLab - diatonisches Harmonie-Modul (Paket WP-81a), reines C11.
 *
 * Siehe pl_harmony.h fuer den Vertrag. Keine Allokation, kein Lock, kein Log.
 */
#include "pl_harmony.h"

#include <math.h>
#include <string.h>

#define PL_HB(k) ((uint16_t)(1u << (k)))

/* Skalen relativer Pitch-Classes zum Grundton (C = 0). */
static const uint16_t kScaleMask[PL_HSCALE_COUNT] = {
    /* Major (Ionian)       */ PL_HB(0) | PL_HB(2) | PL_HB(4) | PL_HB(5)
                              | PL_HB(7) | PL_HB(9) | PL_HB(11),
    /* Natural Minor        */ PL_HB(0) | PL_HB(2) | PL_HB(3) | PL_HB(5)
                              | PL_HB(7) | PL_HB(8) | PL_HB(10),
    /* Harmonic Minor       */ PL_HB(0) | PL_HB(2) | PL_HB(3) | PL_HB(5)
                              | PL_HB(7) | PL_HB(8) | PL_HB(11),
    /* Melodic Minor        */ PL_HB(0) | PL_HB(2) | PL_HB(3) | PL_HB(5)
                              | PL_HB(7) | PL_HB(9) | PL_HB(11),
    /* Dorian               */ PL_HB(0) | PL_HB(2) | PL_HB(3) | PL_HB(5)
                              | PL_HB(7) | PL_HB(9) | PL_HB(10),
    /* Phrygian             */ PL_HB(0) | PL_HB(1) | PL_HB(3) | PL_HB(5)
                              | PL_HB(7) | PL_HB(8) | PL_HB(10),
    /* Lydian               */ PL_HB(0) | PL_HB(2) | PL_HB(4) | PL_HB(6)
                              | PL_HB(7) | PL_HB(9) | PL_HB(11),
    /* Mixolydian           */ PL_HB(0) | PL_HB(2) | PL_HB(4) | PL_HB(5)
                              | PL_HB(7) | PL_HB(9) | PL_HB(10),
    /* Locrian              */ PL_HB(0) | PL_HB(1) | PL_HB(3) | PL_HB(5)
                              | PL_HB(6) | PL_HB(8) | PL_HB(10),
    /* Major Pentatonic     */ PL_HB(0) | PL_HB(2) | PL_HB(4) | PL_HB(7)
                              | PL_HB(9),
    /* Minor Pentatonic     */ PL_HB(0) | PL_HB(3) | PL_HB(5) | PL_HB(7)
                              | PL_HB(10),
    /* Blues                */ PL_HB(0) | PL_HB(3) | PL_HB(5) | PL_HB(6)
                              | PL_HB(7) | PL_HB(10)
};

/* Ein Voicing-Slot: STEP = diatonische Schritte im Gitter,
 * OCTAVE = exakte Semitonen (Oktavbass). */
typedef struct {
    int     kind;        /* 0 = STEP, 1 = OCTAVE */
    int     amount;      /* Schritte oder Semitonen */
    uint8_t role;        /* PL_HarmonyRole */
} PL_HarmonyPart;

#define PL_HSTEP   ( 0 )
#define PL_HOCTAVE ( 1 )

static const PL_HarmonyPart kVoiceParts[PL_HVOICE_SATB_CHOIR][4] = {
    /* 3rd Above */
    { { PL_HSTEP,  +2, PL_HROLE_HIGH_3RD }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } },
    /* 3rd Below */
    { { PL_HSTEP,  -2, PL_HROLE_LOW_3RD  }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } },
    /* 5th / Power */
    { { PL_HSTEP,  +4, PL_HROLE_HIGH_5TH }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } },
    /* Octave Bass */
    { { PL_HOCTAVE, -12, PL_HROLE_BASS }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } },
    /* 3rd + 5th Above */
    { { PL_HSTEP,  +2, PL_HROLE_HIGH_3RD }, { PL_HSTEP, +4, PL_HROLE_HIGH_5TH },
      { 0, 0, 0 }, { 0, 0, 0 } },
    /* Triad Close (melody framed) */
    { { PL_HSTEP,  -2, PL_HROLE_LOW_3RD  }, { PL_HSTEP, +2, PL_HROLE_HIGH_3RD },
      { 0, 0, 0 }, { 0, 0, 0 } },
    /* Triad + Bass */
    { { PL_HOCTAVE, -12, PL_HROLE_BASS }, { PL_HSTEP, -2, PL_HROLE_LOW_3RD },
      { PL_HSTEP, +2, PL_HROLE_HIGH_3RD }, { 0, 0, 0 } },
    /* Triad Open (Drop-2) */
    { { PL_HSTEP,  -5, PL_HROLE_LOW_6TH }, { PL_HSTEP, +2, PL_HROLE_HIGH_3RD },
      { PL_HSTEP,  +4, PL_HROLE_HIGH_5TH }, { 0, 0, 0 } },
    /* 4-Part 7th */
    { { PL_HOCTAVE, -12, PL_HROLE_BASS }, { PL_HSTEP, -2, PL_HROLE_LOW_3RD },
      { PL_HSTEP, +2, PL_HROLE_HIGH_3RD }, { PL_HSTEP, +6, PL_HROLE_HIGH_7TH } },
    /* Cluster */
    { { PL_HOCTAVE, -12, PL_HROLE_BASS }, { PL_HSTEP, -1, PL_HROLE_LOW_2ND },
      { PL_HSTEP,  +1, PL_HROLE_HIGH_2ND }, { PL_HSTEP, +2, PL_HROLE_HIGH_3RD } }
};

static const uint8_t kVoiceCount[PL_HVOICE_COUNT] = {
    1, 1, 1, 1, 2, 2, 3, 3, 4, 4,
    /* WP-81c Choir-Voicings: SATB, 3 Tenors, 3 Altos, Gospel, Bass+Close,
     * Custom (maximal acht konfigurierbare Slots). WP-81d: Big Choir 8v. */
    4, 3, 3, 4, 3, 4, 8
};

/* Akkord-Modus (WP-81b): 1 Schritt = naechster echter Akkordton. Ein
 * BASS-Slot legt den Akkord-Bass 5..17 Halbtoene unter die Melodie. */
typedef struct {
    int     kind;        /* 0 = CHORD_STEP, 1 = CHORD_BASS */
    int     amount;      /* Akkordton-Schritte bzw. 0 fuer Bass */
    uint8_t role;        /* PL_HarmonyRole */
} PL_ChordPart;

#define PL_CSTEP ( 0 )
#define PL_CBASS ( 1 )

static const PL_ChordPart kChordParts[PL_HVOICE_SATB_CHOIR][4] = {
    /* 3rd Above */
    { { PL_CSTEP, +1, PL_HROLE_HIGH_3RD }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } },
    /* 3rd Below */
    { { PL_CSTEP, -1, PL_HROLE_LOW_3RD  }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } },
    /* 5th / Power */
    { { PL_CSTEP, +2, PL_HROLE_HIGH_5TH }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } },
    /* Octave Bass */
    { { PL_CBASS,  0, PL_HROLE_BASS     }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } },
    /* 3rd + 5th Above */
    { { PL_CSTEP, +1, PL_HROLE_HIGH_3RD }, { PL_CSTEP, +2, PL_HROLE_HIGH_5TH },
      { 0, 0, 0 }, { 0, 0, 0 } },
    /* Triad Close (melody framed) */
    { { PL_CSTEP, -1, PL_HROLE_LOW_3RD  }, { PL_CSTEP, +1, PL_HROLE_HIGH_3RD },
      { 0, 0, 0 }, { 0, 0, 0 } },
    /* Triad + Bass */
    { { PL_CBASS,  0, PL_HROLE_BASS     }, { PL_CSTEP, -1, PL_HROLE_LOW_3RD },
      { PL_CSTEP, +1, PL_HROLE_HIGH_3RD }, { 0, 0, 0 } },
    /* Triad Open */
    { { PL_CSTEP, -2, PL_HROLE_LOW_6TH  }, { PL_CSTEP, +1, PL_HROLE_HIGH_3RD },
      { PL_CSTEP, +2, PL_HROLE_HIGH_5TH }, { 0, 0, 0 } },
    /* 4-Part 7th */
    { { PL_CBASS,  0, PL_HROLE_BASS     }, { PL_CSTEP, -1, PL_HROLE_LOW_3RD },
      { PL_CSTEP, +1, PL_HROLE_HIGH_3RD }, { PL_CSTEP, +2, PL_HROLE_HIGH_7TH } },
    /* Cluster */
    { { PL_CBASS,  0, PL_HROLE_BASS     }, { PL_CSTEP, -1, PL_HROLE_LOW_2ND },
      { PL_CSTEP, +1, PL_HROLE_HIGH_2ND }, { PL_CSTEP, +2, PL_HROLE_HIGH_3RD } }
};

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int wrap_pc(int v)
{
    int p = v % 12;
    if (p < 0) p += 12;
    return p;
}

/* WP-82b: Choir-Voicings (SATB und alle Register-Voicings ab 10). */
static int is_choir_voicing(PL_HarmonyVoicing voicing)
{
    const int vi = clamp_int((int)voicing, 0, PL_HVOICE_COUNT - 1);
    return vi >= PL_HVOICE_SATB_CHOIR;
}

uint16_t pl_harmony_scale_mask(int keyRoot, PL_HarmonyScale scale)
{
    const int root = wrap_pc(keyRoot);
    int s = (int)scale;
    uint16_t base, out = 0;
    int k;

    if (s < 0 || s >= PL_HSCALE_COUNT)
        s = PL_HSCALE_MAJOR;
    base = kScaleMask[s];
    for (k = 0; k < 12; ++k) {
        if (base & PL_HB(k))
            out |= (uint16_t)PL_HB(wrap_pc(k + root));
    }
    return (out != 0) ? out : kScaleMask[PL_HSCALE_MAJOR];
}

int pl_harmony_voicing_voice_count(PL_HarmonyVoicing voicing)
{
    const int vi = clamp_int((int)voicing, 0, PL_HVOICE_COUNT - 1);
    return (int)kVoiceCount[vi];
}

/* Naechste erlaubte Note; bei Gleichstand wird aufwaerts bevorzugt. */
static int snap_to_mask(int note, uint16_t mask)
{
    int best = note;
    int bestDist = 1000;
    int cand;

    if (mask == 0)
        return note;
    for (cand = note - 11; cand <= note + 11; ++cand) {
        int pc = wrap_pc(cand);
        int dist;
        if (!(mask & PL_HB(pc)))
            continue;
        dist = (cand >= note) ? (cand - note) : (note - cand);
        if (dist < bestDist || (dist == bestDist && cand > best)) {
            best = cand;
            bestDist = dist;
        }
    }
    return best;
}

/* Naechste Note mit exakt dieser Pitch-Class; Gleichstand aufwaerts. */
static int snap_to_pc(int note, int pc)
{
    const int target = wrap_pc(pc);
    int cand;
    int best = note;
    int bestDist = 1000;

    for (cand = note - 11; cand <= note + 11; ++cand) {
        int dist;
        if (wrap_pc(cand) != target)
            continue;
        dist = (cand >= note) ? (cand - note) : (note - cand);
        if (dist < bestDist || (dist == bestDist && cand > best)) {
            best = cand;
            bestDist = dist;
        }
    }
    return best;
}

/* `steps` diatonische Schritte im 12-Bit-Gitter. */
static int step_degree(int note, uint16_t mask, int dir, int steps)
{
    int n = note;
    if (mask == 0)
        return note;
    if (dir == 0)
        return note;
    while (steps-- > 0) {
        do {
            n += dir;
        } while (!(mask & PL_HB(wrap_pc(n))));
    }
    return n;
}

static int pc_popcount(uint16_t mask)
{
    int n = 0;
    while (mask != 0) {
        n += (mask & 1u) ? 1 : 0;
        mask = (uint16_t)(mask >> 1);
    }
    return n;
}

static int lowest_pc(uint16_t mask)
{
    int pc;
    for (pc = 0; pc < 12; ++pc)
        if (mask & PL_HB(pc))
            return pc;
    return 0;
}

/* Naechster Akkordton strikt ober-/unterhalb der Melodie; `steps` zaehlt
 * Akkordtoene, nicht Halbtoene. Eine Melodienote, die selbst Akkordton ist,
 * wird bewusst NICHT als Schritt 0 gezaehlt (sonst stuende der +1-Slot auf
 * derselben Note). */
static int chord_step(int note, uint16_t mask, int dir, int steps)
{
    int n = note;
    if (mask == 0 || dir == 0)
        return note;
    while (steps-- > 0) {
        do {
            n += dir;
            if (n < -24 || n > 160)
                return note;
        } while (!(mask & PL_HB(wrap_pc(n))));
    }
    return n;
}

/* Akkord-Bass 5..17 Halbtoene unter der Melodie. */
static int chord_bass_below(int note, int pc)
{
    const int target = wrap_pc(pc);
    int n;
    for (n = note - 5; n >= note - 17; --n)
        if (wrap_pc(n) == target)
            return n;
    return snap_to_pc(note - 12, target);
}

/* Entprellzeiten und Toleranzen (Werte bewusst als benannte Konstanten:
 * eine Aenderung wirkt hoerbar und ist eine Design-Entscheidung). */
#define PL_HDEB_ONSET_MS   24.0f  /* frische Silbe: kuerzere Bestaetigung */
#define PL_HDEB_STEP_MS    28.0f  /* Notenwechsel im Gesang */
#define PL_HPAUSE_MS       40.0f  /* ab hier gilt die Silbe als unterbrochen */
/* WP-92b: Pause, ab der `Portamento = Legato` den naechsten Commit snappt
 * (entspricht PL_PORTAMENTO_LEGATO_MS im Voice-Pool). */
#define PL_HPORTA_LEGATO_MS 150.0f
#define PL_HDEB_SEMIS       0.65f /* 30-Cent-Deadband/Hysterese */
/* WP-82b: Bei gleichem Akkord muss eine neue Melodienote im Choir-Register
 * diese Zeit stabil anliegen, bevor die Oberstimmen umgestellt werden. Ein
 * kurzer Gesangs-Dip (unter 90 ms) laesst den Satz damit stehen. */
#define PL_REVOICE_HOLD_MS 90.0f

/* WP-81c: feste Stimmfach-Bereiche (MIDI, inklusive). */
typedef struct {
    int     lo;
    int     hi;
    int     center;
    uint8_t role;
} PL_RegisterSpec;

/* WP-81d: reale Chor-/A-cappella-Spannen, natuerlich ueberlappend. Der Bass
 * deckt (31..50) alle zwoelf Tonklassen mindestens einmal sauber unter D3 ab
 * und muss daher nie eine Oktave hoch springen. */
static const PL_RegisterSpec kRegisters[5] = {
    { 31, 50, 38, PL_HROLE_BASS     },  /* Bass     G1..D3 (D2) */
    { 40, 57, 48, PL_HROLE_BARITONE },  /* Bariton  E2..A3 (C3) */
    { 45, 65, 55, PL_HROLE_TENOR    },  /* Tenor    A2..F4 (G3) */
    { 53, 74, 62, PL_HROLE_ALTO     },  /* Alt      F3..D5 (D4) */
    { 60, 89, 72, PL_HROLE_SOPRANO  }   /* Sopran   C4..F6 (C5) */
};

/* WP-81e: natuerlicher Melodie-Versatz je Stimmfach, damit gestapelte
 * Oberstimmen beim Mitwandern offen bleiben (Bass: fest verankert). */
static const float kRegRelBias[5] = { 0.0f, -5.0f, 0.0f, 4.0f, 9.0f };

/* WP-81e: Registerfenster um die gesungene Note. Nie weiter als -3..+4
 * Oktaven entfernt, damit jeder Faktor innerhalb von
 * PL_FACTOR_MIN (0.125) .. PL_FACTOR_MAX (16.0) bleibt. Ein leeres Fenster
 * (extrem hohe/tiefe Eingabe) faellt auf die naechste Registerkante zurueck. */
static void register_window(int lo, int hi, int locked, int* wLo, int* wHi)
{
    int a = lo, b = hi;
    if (locked - 36 > a) a = locked - 36;
    if (locked + 48 < b) b = locked + 48;
    if (a > b)
        a = b = clamp_int(locked - 36, lo, hi);
    *wLo = a;
    *wHi = b;
}

/* WP-81e: Im Scale-Modus leiten Register-Voicings aus der gesungenen Note
 * einen konsonanten Stufendreiklang ab (I, ii, iii, IV, V, vi). Auf der
 * Leitton-Stufe wird der verminderte Dreiklang durch die Dominante ersetzt
 * (z. B. C#dim auf der 7. Stufe von D-Dur -> A-Dur mit C#). */
static void implied_scale_triad(int locked, uint16_t scaleMask, int* rootPc,
                                uint16_t* triadMask)
{
    int d0 = snap_to_mask(locked, scaleMask);
    int d2 = step_degree(d0, scaleMask, +1, 2);
    int d4 = step_degree(d0, scaleMask, +1, 4);

    if ((d2 - d0) == 3 && (d4 - d0) == 6) {
        d0 = step_degree(d0, scaleMask, -1, 2);
        d2 = step_degree(d0, scaleMask, +1, 2);
        d4 = step_degree(d0, scaleMask, +1, 4);
    }
    *rootPc = wrap_pc(d0);
    *triadMask = (uint16_t)(PL_HB(wrap_pc(d0)) | PL_HB(wrap_pc(d2))
                            | PL_HB(wrap_pc(d4)));
}

/* Slot-Belegung der festen Choir-Voicings (Index = voicing - 10). Die letzte
 * Zeile ist der achtstimmige Grosschor (WP-81d): 2x Bass, 2x Tenor,
 * 2x Alto, 2x Soprano. */
static const uint8_t kChoirSlotMap[7][PL_HARMONY_MAX_CUSTOM_SLOTS] = {
    { PL_HSLOT_BASS, PL_HSLOT_TENOR, PL_HSLOT_ALTO, PL_HSLOT_SOPRANO,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_TENOR, PL_HSLOT_TENOR, PL_HSLOT_TENOR, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_ALTO, PL_HSLOT_ALTO, PL_HSLOT_ALTO, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_BASS, PL_HSLOT_BARITONE, PL_HSLOT_ALTO, PL_HSLOT_SOPRANO,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_BASS, PL_HSLOT_FOLLOW_LOW_3RD, PL_HSLOT_FOLLOW_HIGH_3RD,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF },
    { PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_BASS, PL_HSLOT_BASS, PL_HSLOT_TENOR, PL_HSLOT_TENOR,
      PL_HSLOT_ALTO, PL_HSLOT_ALTO, PL_HSLOT_SOPRANO, PL_HSLOT_SOPRANO }
};

void pl_harmony_init(PL_HarmonyState* st)
{
    int v;
    if (st == NULL)
        return;
    st->lockedMidi = -1;
    st->initialized = 0;
    st->candMidi = -1;
    st->candHoldMs = 0.0f;
    st->unvoicedMs = 0.0f;
    st->onsetPending = 0;
    st->snapAfterPause = 0;
    st->chordGapMs = 0.0f;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        st->prevVoiceMidi[v] = -1;
        st->smoothTargetMidi[v] = -1.0f;
    }
    st->slowDrift = 0.0f;
    st->smoothLockedMidi = -1.0f;
    st->prevGridMask = 0;
    st->prevBassPc = -1;
    st->prevRevoiceLocked = -1;
    st->revoiceHoldMs = 0.0f;
}

void pl_harmony_reset(PL_HarmonyState* st)
{
    pl_harmony_init(st);
}

/* WP-100c: Akkord-Pause im MIDI-Chord-Modus (Chord Hold = Off) wie eine
 * Stimmpause behandeln. Solange kein gueltiger Akkord anliegt, waechst die
 * Pause; sobald sie das Legato-Fenster (portamentoMode ms) ueberschreitet,
 * snappt der naechste Akkord. Always (501) und Off (-1) setzen kein Flag. */
void pl_harmony_notify_chord_gap(PL_HarmonyState* st, float dtMs,
                                 int portamentoMode)
{
    if (st == NULL || !isfinite(dtMs) || !(dtMs > 0.0f))
        return;
    st->chordGapMs += dtMs;
    if (st->chordGapMs > 10000.0f)
        st->chordGapMs = 10000.0f;
    if (portamentoMode >= 0 && portamentoMode < PL_PORTAMENTO_ALWAYS
        && st->chordGapMs > (float)portamentoMode)
        st->snapAfterPause = 1;
}

int pl_harmony_voicing_voice_count_ex(PL_HarmonyVoicing voicing,
                                      const uint8_t* customSlots)
{
    const int vi = clamp_int((int)voicing, 0, PL_HVOICE_COUNT - 1);
    int i, n = 0;

    if (vi != PL_HVOICE_CUSTOM_CHOIR)
        return (int)kVoiceCount[vi];
    if (customSlots == NULL)
        return 0;
    for (i = 0; i < PL_HARMONY_MAX_CUSTOM_SLOTS; ++i) {
        if (customSlots[i] != PL_HSLOT_OFF
            && customSlots[i] < PL_HSLOT_COUNT)
            ++n;
    }
    return n;
}

/* Ist ein Slot ein festes Stimmfach (1..5)? Liefert 0-basierten Index. */
static int register_index_for_slot(uint8_t slot)
{
    if (slot >= PL_HSLOT_BASS && slot <= PL_HSLOT_SOPRANO)
        return (int)slot - 1;
    return -1;
}

/* Naechste Note der Pitch-Class `pc`; bevorzugt die Naehe zu `anchor`,
 * danach niedrigere Note. WP-81e: zuerst im Fenster um die gesungene Note
 * (maximal -3..+4 Oktaven), dann im vollen Bass-Fach, zuletzt geweitet.
 * `used` verhindert exakte Kollisionen, solange ein freier Kandidat
 * existiert. */
static int bass_candidate(int pc, int anchor, int locked, int* found)
{
    const int regLo = kRegisters[0].lo, regHi = kRegisters[0].hi;
    int wLo, wHi, pass;
    int best = -1, bestScore = 0x7fffffff;

    /* WP-81d: exakte Unisono-Dopplung ist im Grosschor ausdruecklich
     * gewuenscht (zwei Baesse auf demselben Ton, gegenlaeufig gepannt). */
    register_window(regLo, regHi, locked, &wLo, &wHi);
    for (pass = 0; pass < 3; ++pass) {
        int lo = regLo, hi = regHi, c;
        if (pass == 0) {
            lo = wLo;
            hi = wHi;
        } else if (pass == 2) {
            lo = regLo - 7;
            hi = regHi + 7;
        }
        for (c = lo; c <= hi; ++c) {
            int score;
            if (wrap_pc(c) != wrap_pc(pc))
                continue;
            score = 2 * ((c >= anchor) ? (c - anchor) : (anchor - c));
            if (score < bestScore || (score == bestScore && c < best)) {
                best = c;
                bestScore = score;
            }
        }
        if (best >= 0)
            break;
    }
    if (found != NULL)
        *found = (best >= 0);
    if (best < 0)
        best = snap_to_pc(clamp_int(anchor, regLo - 7, regHi + 7), pc);
    return best;
}

/* Sammelt alle Gitter-Noten in [lo, hi]. Bleibt die Liste leer, wird der
 * Bereich fuer sehr kleine Akkorde um drei Halbtoene geweitet. */
static int collect_grid_candidates(uint16_t mask, int lo, int hi,
                                   int* out, int cap)
{
    int c, n = 0;
    for (c = lo; c <= hi && n < cap; ++c) {
        if (mask == 0 || (mask & PL_HB(wrap_pc(c))) != 0)
            out[n++] = c;
    }
    if (n == 0 && mask != 0) {
        for (c = lo - 3; c <= hi + 3 && n < cap; ++c) {
            if ((mask & PL_HB(wrap_pc(c))) != 0)
                out[n++] = c;
        }
    }
    if (n == 0) {
        const int snap = snap_to_mask(clamp_int((lo + hi) / 2, 12, 108),
                                      mask);
        out[0] = clamp_int(snap, 12, 108);
        n = 1;
    }
    return n;
}

/* Rollen der Follow-Slots. */
static uint8_t follow_slot_role(uint8_t slot)
{
    switch (slot) {
    case PL_HSLOT_FOLLOW_LOW_3RD:  return PL_HROLE_LOW_3RD;
    case PL_HSLOT_FOLLOW_HIGH_3RD: return PL_HROLE_HIGH_3RD;
    case PL_HSLOT_FOLLOW_HIGH_5TH: return PL_HROLE_HIGH_5TH;
    default:                       return PL_HROLE_NONE;
    }
}

/* Relative Follow-Note um `locked` herum, exakt wie WP-81a/81b. */
static int follow_target(uint8_t slot, int locked, uint16_t mask,
                         int isChordGrid)
{
    const int mag = (slot == PL_HSLOT_FOLLOW_HIGH_5TH) ? 4
                  : (slot == PL_HSLOT_FOLLOW_LOW_3RD) ? 2 : 2;
    const int dir = (slot == PL_HSLOT_FOLLOW_LOW_3RD) ? -1 : 1;
    const int chordSteps = (slot == PL_HSLOT_FOLLOW_HIGH_5TH) ? 2 : 1;

    if (isChordGrid && mask != 0) {
        if (pc_popcount(mask) == 1) {
            const int interval = (mag == 2) ? 7 : 12;
            return locked + dir * interval;
        }
        return chord_step(locked, mask, dir, chordSteps);
    }
    return step_degree(snap_to_mask(locked, mask), mask, dir, mag);
}

/* WP-81c: Register- und Follow-Ziele. Schreibt targetMidi/role/nVoices. */
static void resolve_choir_targets(PL_HarmonyState* st, int locked,
                                  const PL_HarmonyConfig* cfg,
                                  PL_HarmonyResult* out)
{
    uint8_t slots[PL_MAX_VOICES];
    int slotCount = 0;
    int used[PL_MAX_VOICES];
    uint16_t usedUpperPcMask = 0;
    const int maxV = clamp_int(cfg->maxVoices, 0, PL_MAX_VOICES);
    const int vi = clamp_int((int)cfg->voicing, 0, PL_HVOICE_COUNT - 1);
    /* WP-81e: Im Scale-Modus bekommen die Register-Voicings einen aus der
     * Melodie abgeleiteten Stufendreiklang; im MIDI-Chord-Modus bleibt das
     * gespielte Akkordgitter. */
    uint16_t voiceMask = cfg->gridMask;
    int voiceRootPc = (cfg->rootPc >= 0) ? cfg->rootPc : 0;
    int voiceBassPc = cfg->bassPc;
    float motion = cfg->motionPct * 0.01f;
    float motionEff;
    float wStick, wCenter;
    const int sameChord = (st != NULL && st->prevGridMask == cfg->gridMask);
    int v, i;

    if (motion < 0.0f)
        motion = 0.0f;
    if (motion > 1.0f)
        motion = 1.0f;
    /* WP-82b: sanftere Kennlinie. 0 % -> 0.0 und 100 % -> 1.0 bleiben
     * unveraendert (H18-Endpunkte), der mittlere Bereich ist ruhiger
     * (72 % -> 0.62 statt 0.72). */
    motionEff = 0.5f * motion + 0.5f * motion * motion;
    /* Choir Motion: 0 % haelt die Stimmen extrem ruhig (Stickiness 2.0,
     * Zentrums-Anziehung 0.25); 100 % laesst sie mit der Melodie wandern
     * (Stickiness 0.30, Zentrums-Anziehung 2.5). */
    wStick = 2.0f * (1.0f - 0.85f * motionEff);
    wCenter = 0.25f + 2.25f * motionEff;

    if (vi == PL_HVOICE_CUSTOM_CHOIR) {
        for (i = 0; i < PL_HARMONY_MAX_CUSTOM_SLOTS; ++i) {
            const uint8_t s = cfg->customSlots[i];
            if (s != PL_HSLOT_OFF && s < PL_HSLOT_COUNT)
                slots[slotCount++] = s;
        }
    } else {
        const int mapIdx = vi - PL_HVOICE_SATB_CHOIR;
        if (mapIdx >= 0 && mapIdx < 7) {
            for (i = 0; i < PL_HARMONY_MAX_CUSTOM_SLOTS; ++i) {
                if (kChoirSlotMap[mapIdx][i] != PL_HSLOT_OFF)
                    slots[slotCount++] = kChoirSlotMap[mapIdx][i];
            }
        }
    }
    if (slotCount > maxV)
        slotCount = maxV;
    out->nVoices = slotCount;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        used[v] = -1;

    if (cfg->isChordGrid == 0 && slotCount > 0) {
        implied_scale_triad(locked, cfg->gridMask, &voiceRootPc, &voiceMask);
        voiceBassPc = voiceRootPc;
    }

    /* Pass 1: Bass-Register bleibt tief verankert (G1..D3), folgt aber im
     * Scale-Modus dem Dreiklangs-Grundton. */
    for (v = 0; v < slotCount; ++v) {
        int target, found;
        if (slots[v] != PL_HSLOT_BASS)
            continue;
        {
            const int pc = (voiceBassPc >= 0) ? voiceBassPc
                          : ((voiceRootPc >= 0) ? voiceRootPc
                                                : lowest_pc(voiceMask));
            const int anchor = (st != NULL && st->prevVoiceMidi[v] >= 0)
                ? st->prevVoiceMidi[v] : 44;
            target = bass_candidate(pc, anchor, locked, &found);
        }
        target = clamp_int(target, 12, 108);
        out->targetMidi[v] = target;
        out->role[v] = PL_HROLE_BASS;
        used[v] = target;
        if (st != NULL)
            st->prevVoiceMidi[v] = target;
    }

    /* Pass 2: Bariton/Tenor/Alt/Sopran, tief nach hoch. Innerhalb gleicher
     * Stimmfaecher werden die Stimmen sauber aufsteigend gestapelt. */
    for (i = 0; i < 4; ++i) {
        const int reg = i + 1;
        const PL_RegisterSpec* rs = &kRegisters[reg];
        const float regRelBias = kRegRelBias[reg];
        int regLast = -1;
        int wLo, wHi;
        float melodyTarget, desiredCenter;

        register_window(rs->lo, rs->hi, locked, &wLo, &wHi);
        melodyTarget = (float)locked + regRelBias;
        if (melodyTarget < (float)wLo)
            melodyTarget = (float)wLo;
        if (melodyTarget > (float)wHi)
            melodyTarget = (float)wHi;
        desiredCenter = (1.0f - motion) * (float)rs->center
                      + motion * melodyTarget;

        for (v = 0; v < slotCount; ++v) {
            if (register_index_for_slot(slots[v]) != reg)
                continue;
            {
                int cand[64], nc, k, best = -1;
                float bestScore = 0.0f;
                nc = collect_grid_candidates(voiceMask, wLo, wHi, cand, 64);
                for (k = 0; k < nc; ++k) {
                    const int c = cand[k];
                    float score = 0.0f;
                    /* WP-81d: Innerhalb eines Stimmfachs bleibt die Stimme
                     * oberhalb der vorigen (sauberes Aufwaerts-Stapeln). */
                    if (regLast >= 0 && c <= regLast)
                        continue;
                    if (st != NULL && st->prevVoiceMidi[v] >= 0)
                        score += wStick * (float)((c >= st->prevVoiceMidi[v])
                                      ? (c - st->prevVoiceMidi[v])
                                      : (st->prevVoiceMidi[v] - c));
                    else if (regLast >= 0)
                        /* Naechste Stimme desselben Fachs: naechster Ton
                         * oberhalb der vorigen, nicht der Fernste zum
                         * Fach-Zentrum. Das haelt den Satz geschlossen. */
                        score += 2.0f * (float)(c - regLast);
                    else
                        score += (float)c;   /* erster Lock: von unten */
                    /* WP-82b: Schalt-Hysterese auf demselben Akkord. Eine
                     * Stimme bleibt liegen, solange der neue Kandidat nicht
                     * deutlich besser ist; das verhindert das Umklappen bei
                     * einem fast gleichen Score. */
                    if (sameChord && st != NULL && st->prevVoiceMidi[v] >= 0
                        && c != st->prevVoiceMidi[v])
                        score += 3.0f * (1.0f - 0.5f * motionEff);
                    score += wCenter * fabsf((float)c - desiredCenter);
                    if (used[v] >= 0 && used[v] == c)
                        score += 40.0f;
                    {
                        int u;
                        for (u = 0; u < slotCount; ++u)
                            if (u != v && used[u] == c)
                                score += 40.0f;
                    }
                    if ((usedUpperPcMask & PL_HB(wrap_pc(c))) != 0)
                        score += 20.0f;
                    if (cfg->avoidLead != 0 && c == locked)
                        score += 60.0f;
                    if (best < 0 || score < bestScore
                        || (score == bestScore && c < best)) {
                        bestScore = score;
                        best = c;
                    }
                }
                if (best < 0) {
                    /* Kein Kandidat oberhalb der Unterstimme: Ordnung
                     * aufweichen, aber die Kollisionsregeln behalten. */
                    for (k = 0; k < nc; ++k) {
                        const int c = cand[k];
                        float score = 2.0f * fabsf((float)c - desiredCenter);
                        int u;
                        for (u = 0; u < slotCount; ++u)
                            if (used[u] == c)
                                score += 40.0f;
                        if (cfg->avoidLead != 0 && c == locked)
                            score += 60.0f;
                        if (best < 0 || score < bestScore
                            || (score == bestScore && c < best)) {
                            bestScore = score;
                            best = c;
                        }
                    }
                }
                if (best < 0)
                    best = clamp_int((int)(desiredCenter + 0.5f), 12, 108);
                best = clamp_int(best, 12, 108);
                out->targetMidi[v] = best;
                out->role[v] = rs->role;
                used[v] = best;
                regLast = best;
                usedUpperPcMask |= PL_HB(wrap_pc(best));
                if (st != NULL)
                    st->prevVoiceMidi[v] = best;
            }
        }
    }

    /* Pass 3: Follow-Slots relativ um die gesungene Note. */
    for (v = 0; v < slotCount; ++v) {
        int target;
        if (follow_slot_role(slots[v]) == PL_HROLE_NONE)
            continue;
        target = follow_target(slots[v], locked, cfg->gridMask,
                               cfg->isChordGrid);
        if (cfg->avoidLead != 0 && target == locked)
            target = follow_target(slots[v], locked + 1, cfg->gridMask,
                                   cfg->isChordGrid);
        target = clamp_int(target, 12, 108);
        out->targetMidi[v] = target;
        out->role[v] = follow_slot_role(slots[v]);
        used[v] = target;
        if (st != NULL)
            st->prevVoiceMidi[v] = target;
    }
}

/*
 * WP-81d: mittig verankerte Chor-Stereo-Position.
 *
 * Der Bass bleibt in der Mitte; bei zwei Baessen steht er eng gegenlaeufig
 * (+-0.15), damit das Fundament zusammenhaelt. Die Oberstimmen werden in
 * Slot-Reihenfolge zu symmetrischen L/R-Paaren gruppiert. Bei ungerader Zahl
 * bleibt die hoechste Oberstimme mittig, die uebrigen Paare weiten sich von
 * 0.55 bis 1.0. Alle Werte sind Einheitsbereich; die Poly-Engine skaliert
 * mit `Stereo Spread`.
 */
static void compute_harmony_pans(PL_HarmonyResult* out)
{
    int bassPos[PL_MAX_VOICES];
    int upperPos[PL_MAX_VOICES];
    int nBass = 0, nUpper = 0, v, p;

    for (v = 0; v < PL_MAX_VOICES; ++v)
        out->pan[v] = 0.0f;
    for (v = 0; v < out->nVoices && v < PL_MAX_VOICES; ++v) {
        if (out->role[v] == PL_HROLE_BASS)
            bassPos[nBass++] = v;
        else
            upperPos[nUpper++] = v;
    }

    for (v = 0; v < nBass; ++v) {
        if (nBass == 1)
            out->pan[bassPos[v]] = 0.0f;
        else
            out->pan[bassPos[v]] = -0.15f
                + 0.30f * (float)v / (float)(nBass - 1);
    }

    if (nUpper == 0)
        return;
    if (nUpper == 1) {
        out->pan[upperPos[0]] = 0.0f;
        return;
    }
    if ((nUpper % 2) == 0) {
        const int P = nUpper / 2;
        for (p = 0; p < P; ++p) {
            const float w = (P == 1)
                ? 1.0f
                : 0.45f + 0.55f * (float)p / (float)(P - 1);
            out->pan[upperPos[2 * p]]     = -w;
            out->pan[upperPos[2 * p + 1]] =  w;
        }
    } else {
        const int P = (nUpper - 1) / 2;
        /* Hoechste Oberstimme bleibt mittig (SATB: Sopran). */
        out->pan[upperPos[nUpper - 1]] = 0.0f;
        for (p = 0; p < P; ++p) {
            const float w = (P == 1)
                ? 0.90f
                : 0.55f + 0.45f * (float)p / (float)(P - 1);
            out->pan[upperPos[2 * p]]     = -w;
            out->pan[upperPos[2 * p + 1]] =  w;
        }
    }
}

/* Gemeinsame Aufloesung nach der Entprellung: Ziele, Rollen, Stimmenzahl.
 * Die Faktoren rechnet `apply_live_factors` in JEDEM klingenden Block neu. */
static void resolve_targets(PL_HarmonyState* st, float inputMidiF, int locked,
                            const PL_HarmonyConfig* cfg, float dtMs, int voiced,
                            PL_HarmonyResult* out)
{
    const int vi = clamp_int((int)cfg->voicing, 0, PL_HVOICE_COUNT - 1);
    const int maxV = clamp_int(cfg->maxVoices, 0, PL_MAX_VOICES);
    const int chordMode = cfg->isChordGrid && cfg->gridMask != 0
                          && pc_popcount(cfg->gridMask) >= 2;
    const int singleChordNote = cfg->isChordGrid && cfg->gridMask != 0
                                && pc_popcount(cfg->gridMask) == 1;
    const int snapped = (cfg->gridMask != 0)
        ? snap_to_mask(locked, cfg->gridMask) : locked;
    int v;

    (void)inputMidiF;
    (void)dtMs;
    (void)voiced;

    if (vi < PL_HVOICE_SATB_CHOIR) {
        const int nv = clamp_int((int)kVoiceCount[vi], 0, maxV);
        out->nVoices = nv;
        for (v = 0; v < nv; ++v) {
            int target;
            uint8_t role;
            int nudge = 0;

            if (chordMode) {
                const PL_ChordPart* part = &kChordParts[vi][v];
                const int bpc = (cfg->bassPc >= 0) ? cfg->bassPc
                               : ((cfg->rootPc >= 0) ? cfg->rootPc
                                                     : lowest_pc(cfg->gridMask));
                role = part->role;
                if (part->kind == PL_CBASS) {
                    target = chord_bass_below(locked, bpc);
                } else {
                    target = chord_step(locked, cfg->gridMask,
                                        (part->amount >= 0) ? 1 : -1,
                                        (part->amount >= 0) ? part->amount
                                                            : -part->amount);
                    if (cfg->avoidLead != 0 && target == locked)
                        nudge = (part->amount >= 0) ? 1 : -1;
                }
            } else if (singleChordNote) {
                const PL_HarmonyPart* part = &kVoiceParts[vi][v];
                role = part->role;
                if (part->kind == PL_HOCTAVE) {
                    target = locked + part->amount;
                    if (cfg->bassPc >= 0 && part->role == PL_HROLE_BASS)
                        target = snap_to_pc(target, cfg->bassPc);
                } else {
                    const int mag = (part->amount >= 0) ? part->amount
                                                       : -part->amount;
                    const int interval = (mag == 2) ? 7 : 12;
                    target = locked + ((part->amount >= 0) ? interval
                                                           : -interval);
                }
            } else {
                const PL_HarmonyPart* part = &kVoiceParts[vi][v];
                role = part->role;
                if (part->kind == PL_HOCTAVE) {
                    target = snapped + part->amount;
                    if (cfg->bassPc >= 0 && part->role == PL_HROLE_BASS)
                        target = snap_to_pc(target, cfg->bassPc);
                } else {
                    target = step_degree(snapped, cfg->gridMask,
                                         (part->amount >= 0) ? 1 : -1,
                                         (part->amount >= 0) ? part->amount
                                                             : -part->amount);
                    if (cfg->avoidLead != 0 && target == locked)
                        nudge = (part->amount >= 0) ? 1 : -1;
                }
            }
            if (nudge != 0) {
                /* Einen Gitterschritt in die Richtung des Slots weiter. */
                target = step_degree(snapped, cfg->gridMask, nudge, 1);
            }
            target = clamp_int(target, 12, 108);
            out->targetMidi[v] = target;
            out->role[v] = role;
            if (st != NULL)
                st->prevVoiceMidi[v] = target;
        }
    } else {
        resolve_choir_targets(st, locked, cfg, out);
    }
}

/*
 * WP-81e: Faktor in jedem klingenden Block gegen die LIVE-Eingangshoehe.
 *
 * Der Glide laeuft ausschliesslich auf der Zieltonhoehe
 * (`st->smoothTargetMidi[]`), NIEMALS auf dem Faktor. Dadurch erzeugt ein
 * Melodiesprung vor dem Entprell-Commit keinen Zacken (der Faktor folgt der
 * neuen Eingangshoehe sofort, die klingende Chornote bleibt stehen), und der
 * Wechsel zwischen zwei Chornoten gleitet trotzdem klickfrei.
 *
 * WP-91: Auch die gerastete Bezugsnote laeuft mit derselben Zeitkonstante
 * (`st->smoothLockedMidi`). Ein Skalenschritt aendert dann `inputMidiF -
 * smoothLocked` nicht mehr schlagartig; der Rueckwaerts-Schlenker an jeder
 * Tonstufen-Grenze verschwindet. Im Scale-Modus wird `dev` bewusst NICHT auf
 * +-1 HT geklemmt, damit sowohl langsame Glissandi als auch weite Spruenge die
 * Stimme sauber tragen. Im MIDI-Chord-Modus bleibt die +-1-HT-Klemme, damit
 * statische Akkordstimmen waehrend der Entprellung nicht vom Akkord gezogen
 * werden.
 *
 * WP-99c: Waehrend der 24-ms-Onset-Entprellung einer frischen Silbe nach
 * Pause (`!commit && st->onsetPending != 0`) liegt `inputMidiF` bereits auf
 * der NEUEN Note, `smoothLocked` aber absichtlich noch auf der alten. Ohne
 * `freezeDev` wuerde dieser Sprung als Rest-Abweichung auf alle Stimmen
 * addiert und als kurzer Pitch-Zacken hoerbar. `freezeDev` setzt `dev` daher
 * exakt auf 0. Zusaetzlich gilt die +-1-HT-Klemme jetzt auch fuer
 * Choir-Register im Scale-Modus (wie MIDI Chord), damit ein weiter Sprung
 * waehrend der 28-ms-Entprellung die festen Stimmlagen nicht aus dem
 * Register zieht. Parallele Glissandi (WP-91, nicht-choir) bleiben
 * unveraendert.
 *
 * WP-92b: `snapNow != 0`, `Portamento = Off` oder `glideMs <= 0` setzen Ziel-
 * und Bezugsnote sofort (kein 22-ms-Minimum mehr). Nur ein aktives Portamento
 * mit `glideMs > 0` glaettet mit genau dieser Zeitkonstante.
 */
static void apply_live_factors(PL_HarmonyState* st, float inputMidiF,
                               int locked, const PL_HarmonyConfig* cfg,
                               float dtMs, int snapNow, int freezeDev,
                               PL_HarmonyResult* out)
{
    float dev, devAfterPull, keptDev, snap01, smoothLocked;
    const int doSnap = (cfg->portamentoMode < 0) || !(cfg->glideMs > 0.0f)
                       || (snapNow != 0);
    const float effTargetGlideMs = doSnap ? 0.0f : cfg->glideMs;
    int v;

    /* WP-91: Bezugsnote mit exakt derselben Einpol-Glaettung wie das Ziel. */
    if (st == NULL) {
        smoothLocked = (float)locked;
    } else {
        if (st->smoothLockedMidi < 0.0f || dtMs <= 0.0f || doSnap) {
            /* Kalter Start bzw. Snap: Bezugsnote sofort setzen. */
            st->smoothLockedMidi = (float)locked;
        } else {
            const float a = 1.0f - expf(-dtMs / effTargetGlideMs);
            st->smoothLockedMidi += ((float)locked - st->smoothLockedMidi) * a;
        }
        smoothLocked = st->smoothLockedMidi;
    }

    /* Pitch Snap/Pull: dev = Abweichung der Stimme von der Bezugsnote.
     * WP-99c: Waehrend der Onset-Entprellung einer frischen Silbe ist der
     * Melodiesprung noch nicht committet -> kein Vibrato-/Ausdrucksrest auf
     * der alten Note. */
    if (freezeDev != 0) {
        dev = 0.0f;
    } else {
        dev = inputMidiF - smoothLocked;
        if (cfg->isChordGrid != 0 || is_choir_voicing(cfg->voicing)) {
            /* MIDI Chord und Choir-Register (auch im Scale-Modus): grosse
             * Melodiespruenge duerfen statische Stimmen waehrend der
             * Entprellung nicht aus dem Akkord/Register ziehen. */
            if (dev > 1.0f) dev = 1.0f;
            if (dev < -1.0f) dev = -1.0f;
        }
    }
    devAfterPull = dev;
    if (cfg->pullSec > 0.02f && dtMs > 0.0f && st != NULL) {
        const float dtSec = dtMs * 0.001f;
        const float alpha = 1.0f - expf(-dtSec / cfg->pullSec);
        if (st->slowDrift == 0.0f) {
            /* Erster Block nach Onset/Notenwechsel: voller Ausdruck bleibt
             * erhalten, der Filter startet erst im naechsten Block. */
            if (dev != 0.0f)
                st->slowDrift = dev * alpha;
        } else {
            st->slowDrift += (dev - st->slowDrift) * alpha;
            devAfterPull = dev - st->slowDrift;
        }
    } else if (st != NULL) {
        st->slowDrift = 0.0f;
    }
    snap01 = cfg->snapPct * 0.01f;
    if (snap01 < 0.0f) snap01 = 0.0f;
    if (snap01 > 1.0f) snap01 = 1.0f;
    keptDev = devAfterPull * (1.0f - snap01);
    /* Snap >= 99.5 %: strikt null Rest-Abweichung. Damit kann auch ein
     * grosser Melodiesprung waehrend der Entprellung keinen Zacken bauen. */
    if (snap01 >= 0.995f)
        keptDev = 0.0f;

    for (v = 0; v < out->nVoices && v < PL_MAX_VOICES; ++v) {
        float smooth;
        float semis, f;

        if (st == NULL) {
            smooth = (float)out->targetMidi[v];
        } else {
            if (st->smoothTargetMidi[v] < 0.0f || dtMs <= 0.0f || doSnap) {
                /* Kalter Start / neu belegter Slot / Snap: Ziel sofort. */
                st->smoothTargetMidi[v] = (float)out->targetMidi[v];
            } else {
                const float a = 1.0f - expf(-dtMs / effTargetGlideMs);
                st->smoothTargetMidi[v] += ((float)out->targetMidi[v]
                                            - st->smoothTargetMidi[v]) * a;
            }
            smooth = st->smoothTargetMidi[v];
        }
        semis = (smooth - inputMidiF) + keptDev;
        f = powf(2.0f, semis / 12.0f);
        if (!isfinite(f))
            f = 1.0f;
        if (f < 0.125f) f = 0.125f;
        if (f > 16.0f)  f = 16.0f;
        out->factor[v] = f;
    }
    if (st != NULL) {
        for (v = out->nVoices; v < PL_MAX_VOICES; ++v)
            st->smoothTargetMidi[v] = -1.0f;
    }
}

/* Kandidatenzone nachfuehren: Frames innerhalb von 0.65 Halbtoenen um die
 * Kandidatennote zaehlen als dieselbe Zone und sammeln Haltezeit. */
static void h_track_candidate(PL_HarmonyState* st, float inputMidiF,
                              float dtMs)
{
    if (st->candMidi < 0
        || fabsf(inputMidiF - (float)st->candMidi) > PL_HDEB_SEMIS) {
        st->candMidi = (int)lroundf(inputMidiF);
        st->candHoldMs = dtMs;
    } else {
        st->candHoldMs += dtMs;
    }
}

static void resolve_grid_impl(PL_HarmonyState* st,
                              float inputMidiF,
                              const PL_HarmonyConfig* cfg,
                              float dtMs,
                              int voiced,
                              PL_HarmonyResult* out)
{
    int locked, commit = 0;
    int wasOnset = 0, oldLocked = -1, wasInitialized = 0;
    int snapNow = 1;

    if (out == NULL || cfg == NULL)
        return;

    if (!isfinite(dtMs) || dtMs < 0.0f)
        dtMs = 0.0f;

    if (st != NULL) {
        if (!voiced) {
            /* Stimmlos: Silbenpause messen, Rastung aber NICHT veraendern
             * (bisheriges Einfrieren waehrend Konsonanten/Pausen). `*out`
             * bleibt unangetastet, damit der Aufrufer die letzte Harmonie
             * weiterklingen laesst. */
            st->unvoicedMs += dtMs;
            if (st->unvoicedMs > 1000.0f)
                st->unvoicedMs = 1000.0f;
            /* WP-100c: Pause gegen das LIVE-Fenster (portamentoMode ms) pruefen.
             * Bei Overlap (0) genuegt bereits ein stimmloser Block. */
            if (cfg->portamentoMode >= 0
                && cfg->portamentoMode < PL_PORTAMENTO_ALWAYS
                && st->unvoicedMs > (float)cfg->portamentoMode)
                st->snapAfterPause = 1;
            if (st->unvoicedMs >= PL_HPAUSE_MS) {
                st->onsetPending = 1;
                st->candMidi = -1;
                st->candHoldMs = 0.0f;
            }
            return;
        }

        /* WP-100c: Portamento-Semantik wie bei losgelassenen MIDI-Tasten.
         * Off (-1) snappt immer; 0..500 prueft die Pause gegen das Fenster;
         * Always (501) gleitet (bei glideMs > 0) auch nach langer Pause. */
        st->chordGapMs = 0.0f;      /* gueltiger Akkord/Skalen-Frame laeuft */
        if (cfg->portamentoMode < 0) {
            snapNow = 1;
            st->snapAfterPause = 0;
        } else if (cfg->portamentoMode >= PL_PORTAMENTO_ALWAYS) {
            snapNow = 0;
            st->snapAfterPause = 0;
        } else {
            /* 0..500 ms Legato-Fenster: auch den aktuellen unvoicedMs pruefen,
             * falls der Nutzer den Regler waehrend der Pause enger gestellt hat. */
            if (st->unvoicedMs > (float)cfg->portamentoMode)
                st->snapAfterPause = 1;
            snapNow = (st->snapAfterPause != 0) ? 1 : 0;
        }

        st->unvoicedMs = 0.0f;
        if (!isfinite(inputMidiF)) {
            if (st->initialized)
                inputMidiF = (float)st->lockedMidi;
            else
                inputMidiF = 60.0f;
        }

        wasOnset = st->onsetPending;
        oldLocked = st->lockedMidi;
        wasInitialized = st->initialized;

        if (!st->initialized) {
            /* Erster Ton: Ansatz muss ~24 ms stabil sein, dann rastet die
             * Note. Einzelaufrufe (dtMs >= 24) rasten sofort. */
            h_track_candidate(st, inputMidiF, dtMs);
            if (st->candHoldMs >= PL_HDEB_ONSET_MS
                || dtMs >= PL_HDEB_ONSET_MS) {
                st->lockedMidi = st->candMidi;
                st->initialized = 1;
                st->onsetPending = 0;
                st->candMidi = -1;
                st->candHoldMs = 0.0f;
                commit = 1;
            }
        } else if (st->onsetPending) {
            /* Frische Silbe nach Pause: gleiche Note wie vorher -> sofort
             * weiter; neue Note erst nach ~24 ms stabiler Lage. */
            if (fabsf(inputMidiF - (float)st->lockedMidi) <= PL_HDEB_SEMIS) {
                st->onsetPending = 0;
                st->candMidi = -1;
                st->candHoldMs = 0.0f;
                commit = 1;
            } else {
                h_track_candidate(st, inputMidiF, dtMs);
                if (st->candHoldMs >= PL_HDEB_ONSET_MS) {
                    st->lockedMidi = st->candMidi;
                    st->onsetPending = 0;
                    st->candMidi = -1;
                    st->candHoldMs = 0.0f;
                    commit = 1;
                }
            }
        } else if (fabsf(inputMidiF - (float)st->lockedMidi) <= PL_HDEB_SEMIS) {
            /* Innerhalb der 30-Cent-Hysterese: Rastung halten. */
            st->candMidi = -1;
            st->candHoldMs = 0.0f;
            commit = 1;
        } else {
            /* Echter Notenwechsel: erst nach ~28 ms stabiler neuer Lage. */
            h_track_candidate(st, inputMidiF, dtMs);
            if (st->candHoldMs >= PL_HDEB_STEP_MS) {
                st->lockedMidi = st->candMidi;
                st->candMidi = -1;
                st->candHoldMs = 0.0f;
                commit = 1;
            }
        }

        /* WP-81e: Nur die ZIELNOTEN warten auf den Commit. Solange eine
         * Harmonie klingt, laufen die Faktoren trotzdem in jedem Block gegen
         * die LIVE-Eingangshoehe weiter (kein Zacken waehrend der 28 ms). */
        if (!commit && !(st->initialized && out->nVoices > 0))
            return;
        locked = st->lockedMidi;
        /* Jede neue Note und jede frische Silbe startet 100 % konsonant. */
        if (!wasInitialized || wasOnset || locked != oldLocked)
            st->slowDrift = 0.0f;

        {
            /* WP-82b: Akkord-/Gitterwechsel sofort umsetzen. Nur bei
             * GLEICHEM Akkord und Choir-Register wartet eine neue
             * Melodienote PL_REVOICE_HOLD_MS, bevor die Oberstimmen
             * umgestellt werden; bis dahin laufen die Faktoren weiter. */
            const int gridChanged = wasInitialized
                && (st->prevGridMask != cfg->gridMask
                    || st->prevBassPc != cfg->bassPc);
            const int holdGate = wasInitialized
                && is_choir_voicing(cfg->voicing)
                && cfg->isChordGrid != 0
                && out->nVoices > 0;
            int revoice = commit;

            if (gridChanged) {
                revoice = 1;
                st->prevRevoiceLocked = locked;
                st->revoiceHoldMs = 0.0f;
            } else if (holdGate) {
                if (locked != st->prevRevoiceLocked) {
                    st->prevRevoiceLocked = locked;
                    st->revoiceHoldMs = dtMs;
                } else if (st->revoiceHoldMs > 0.0f) {
                    st->revoiceHoldMs += dtMs;
                }
                if (st->revoiceHoldMs > 0.0f) {
                    revoice = (st->revoiceHoldMs >= PL_REVOICE_HOLD_MS);
                    if (revoice)
                        st->revoiceHoldMs = 0.0f;
                } else {
                    /* Keine offene Melodieaenderung: wie bisher. */
                    revoice = commit;
                }
            } else if (!wasInitialized && commit) {
                st->prevRevoiceLocked = locked;
                st->revoiceHoldMs = 0.0f;
            }

            if (revoice) {
                memset(out, 0, sizeof(*out));
                out->activeMask = cfg->gridMask;
                resolve_targets(st, inputMidiF, locked, cfg, dtMs, voiced,
                                out);
                compute_harmony_pans(out);
                st->prevGridMask = cfg->gridMask;
                st->prevBassPc = cfg->bassPc;
                /* WP-92b: Erst nach dem Commit der neuen Phrase-Ziele ist der
                 * Pause-Snap verbraucht (die 24-ms-Onset-Entprellung darf ihn
                 * nicht vorher entwaffnen). */
                st->snapAfterPause = 0;
            }
        }
    } else {
        locked = isfinite(inputMidiF) ? (int)lroundf(inputMidiF) : 60;
        memset(out, 0, sizeof(*out));
        out->activeMask = cfg->gridMask;
        resolve_targets(st, inputMidiF, locked, cfg, dtMs, voiced, out);
        compute_harmony_pans(out);
        snapNow = 1;
    }

    {
        /* WP-99c: Onset-Entprellung nach einer Pause einfrieren, damit der
         * bereits gesprungene `inputMidiF` nicht als Zacken auf alle Stimmen
         * addiert wird. */
        const int freezeDev = (!commit && st != NULL
                               && st->onsetPending != 0) ? 1 : 0;
        apply_live_factors(st, inputMidiF, locked, cfg, dtMs, snapNow,
                           freezeDev, out);
    }
}


void pl_harmony_resolve_ex(PL_HarmonyState* st,
                           float inputMidiF,
                           const PL_HarmonyConfig* cfg,
                           float dtMs,
                           int voiced,
                           PL_HarmonyResult* out)
{
    resolve_grid_impl(st, inputMidiF, cfg, dtMs, voiced, out);
}

static void make_compat_config(PL_HarmonyConfig* cfg,
                               uint16_t gridMask, int rootPc, int bassPc,
                               PL_HarmonyVoicing voicing, int quantizedTrack,
                               int maxVoices, int isChordGrid)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->gridMask = gridMask;
    cfg->rootPc = rootPc;
    cfg->bassPc = bassPc;
    cfg->isChordGrid = isChordGrid;
    cfg->voicing = voicing;
    /* Einzelaufruf-Kompatibilitaet: Glide 0 ms und Portamento Off (sofortiges
     * Snappen, kein internes Minimum) sowie statisches Pad (Choir Motion 0 %). */
    cfg->glideMs = 0.0f;
    cfg->portamentoMode = PL_PORTAMENTO_OFF;
    cfg->motionPct = 0.0f;
    cfg->snapPct = (quantizedTrack != 0) ? 100.0f : 0.0f;
    cfg->pullSec = 0.0f;
    cfg->avoidLead = 0;
    cfg->maxVoices = maxVoices;
}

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
                                PL_HarmonyResult* out)
{
    PL_HarmonyConfig cfg;
    make_compat_config(&cfg, gridMask, rootPc, bassPc, voicing,
                       quantizedTrack, maxVoices, 0);
    resolve_grid_impl(st, inputMidiF, &cfg, dtMs, voiced, out);
}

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
                                 PL_HarmonyResult* out)
{
    PL_HarmonyConfig cfg;
    make_compat_config(&cfg, gridMask, rootPc, bassPc, voicing,
                       quantizedTrack, maxVoices, 1);
    resolve_grid_impl(st, inputMidiF, &cfg, dtMs, voiced, out);
}

void pl_harmony_resolve_grid(PL_HarmonyState* st,
                             float inputMidiF,
                             uint16_t gridMask,
                             int rootPc,
                             int bassPc,
                             PL_HarmonyVoicing voicing,
                             int quantizedTrack,
                             int maxVoices,
                             PL_HarmonyResult* out)
{
    /* Einzelaufruf-Semantik: grosser Zeitschritt, immer tonal -> sofortige
     * Rastung wie vor der Entprellung (H1..H5 bleiben bit-identisch). */
    pl_harmony_resolve_grid_dt(st, inputMidiF, gridMask, rootPc, bassPc,
                               voicing, quantizedTrack, maxVoices,
                               100.0f, 1, out);
}

const char* pl_harmony_role_short(uint8_t role)
{
    switch (role) {
    case PL_HROLE_BASS:      return "Bass";
    case PL_HROLE_LOW_6TH:   return "-6th";
    case PL_HROLE_LOW_3RD:   return "-3rd";
    case PL_HROLE_LOW_2ND:   return "-2nd";
    case PL_HROLE_HIGH_2ND:  return "+2nd";
    case PL_HROLE_HIGH_3RD:  return "+3rd";
    case PL_HROLE_HIGH_5TH:  return "+5th";
    case PL_HROLE_HIGH_7TH:  return "+7th";
    case PL_HROLE_OCTAVE_UP: return "Oct+";
    case PL_HROLE_BARITONE:  return "Bari";
    case PL_HROLE_TENOR:     return "Tenor";
    case PL_HROLE_ALTO:      return "Alto";
    case PL_HROLE_SOPRANO:   return "Sopr";
    case PL_HROLE_NONE:
    default:                 return "-";
    }
}
