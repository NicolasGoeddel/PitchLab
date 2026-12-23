/*
 * PitchLab - diatonisches Harmonie-Modul (Paket WP-81a), reines C11.
 *
 * Siehe pl_harmony.h fuer den Vertrag. Keine Allokation, kein Lock, kein Log.
 */
#include "pl_harmony.h"
#include "pl_chord_detect.h"   /* WP-102: PL_ChordQuality */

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

/* WP-117: Direct Scale Voronoi & Pitch-Slope Gate constants (audible design
 * parameters - do not tune silently). */
#define PL_HSCALE_HYST_FRAC        0.65f /* Schmitt threshold fraction of diatonic gap */
#define PL_HCHOIR_SCALE_HYST_FRAC  0.70f /* Choir vibrato-safe fraction of diatonic gap */
#define PL_HSLOPE_TAU_MS          10.0f  /* EMA time constant for df0/dt (cents/ms) */
#define PL_HSLOPE_CLAMP_CT_MS     40.0f  /* clamp octave-glitch spikes on derivative */
#define PL_HSLOPE_ONSET_CT_MS      1.5f  /* steep onset slide threshold (ct/ms) */
#define PL_HSLOPE_VETO_CT_MS       0.7f  /* directional veto threshold (ct/ms) */
#define PL_HONSET_MAX_WAIT_MS     55.0f  /* hard cap on onset Wait-for-Landing */
#define PL_HINTERVAL_GLIDE_MS     25.0f  /* min interval portamento for Snap < 100 % */

/* WP-102: Vibrato-/Schiefgesang-fester Lead-Anker (nur Choir-Voicings). */
#define PL_CHOIR_VIB_TAU_MS     100.0f
#define PL_CHOIR_DEADBAND_SEMIS   0.70f
#define PL_CHOIR_SMALL_CONFIRM_MS 50.0f
#define PL_CHOIR_MED_CONFIRM_MS   65.0f
#define PL_CHOIR_LEAP_CONFIRM_MS  40.0f
#define PL_CHOIR_EMA_TAU_SEC       6.0f

/* WP-102: Bitmask-DP fuer das Voice-Leading. WP-116: bis zu 16 Register-
 * Slots (Custom Choir 16 Stimmen), weiterhin rein auf dem Stack. */
#define PL_VL_MAX_CANDS 24
#define PL_VL_MAX_REG   16
#define PL_VL_MAX_BITS  32
#define PL_VL_INF       1.0e30f

/* WP-81c: feste Stimmfach-Bereiche (MIDI, inklusive). WP-102: zusaetzlich
 * halbe Spanne (Komfort-Zone), Melodie-/Voice-Leading-Gewicht je Fach. */
typedef struct {
    int     lo;
    int     hi;
    float   center;
    uint8_t role;
    float   halfSpan;
    float   motionScale;
    float   vlScale;
} PL_RegisterSpec;

/* WP-81d: reale Chor-/A-cappella-Spannen, natuerlich ueberlappend. Der Bass
 * deckt (31..50) alle zwölf Tonklassen mindestens einmal sauber unter D3 ab
 * und muss daher nie eine Oktave hoch springen. */
static const PL_RegisterSpec kRegisters[5] = {
    { 31, 50, 40.5f, PL_HROLE_BASS,     9.5f,  0.25f, 0.35f }, /* G1..D3 */
    { 40, 57, 48.5f, PL_HROLE_BARITONE, 8.5f,  0.85f, 1.00f }, /* E2..A3 */
    { 45, 65, 55.0f, PL_HROLE_TENOR,   10.0f,  1.00f, 1.00f }, /* A2..F4 */
    { 53, 74, 63.5f, PL_HROLE_ALTO,    10.5f,  1.00f, 1.00f }, /* F3..D5 */
    { 60, 89, 72.0f, PL_HROLE_SOPRANO, 12.0f,  1.00f, 1.00f }  /* C4..F6 */
};

static float clamp_f(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* WP-117: Direkte Skalen-Quantisierung (Voronoi-Zone). Liefert die naechste
 * aktive Skalennote; bei Gleichstand (innerhalb 1e-5) gewinnt die hoehere
 * Note, damit exakte Mittelpunkte deterministisch aufwaerts bleiben. */
static int nearest_scale_note(float midiF, uint16_t mask)
{
    int base, best, c;
    float bestDist = 1.0e9f;

    if (!isfinite(midiF))
        midiF = 60.0f;
    if (mask == 0)
        return clamp_int((int)lroundf(midiF), 0, 127);
    midiF = clamp_f(midiF, 0.0f, 127.0f);
    base = (int)floorf(midiF);
    best = clamp_int(base, 0, 127);
    for (c = base - 11; c <= base + 11; ++c) {
        float dist;
        if (c < 0 || c > 127)
            continue;
        if (!(mask & PL_HB(wrap_pc(c))))
            continue;
        dist = fabsf(midiF - (float)c);
        if (dist < bestDist - 1.0e-5f
            || (fabsf(dist - bestDist) <= 1.0e-5f && c > best)) {
            best = c;
            bestDist = dist;
        }
    }
    return clamp_int(best, 0, 127);
}

/* WP-117: Naechste Skalennote strikt ueber/unter `cur`. Harte Iterations-
 * grenze (12) als Schutz gegen defekte Masken. */
static int scale_neighbor(int cur, uint16_t mask, int dir)
{
    int k;
    if (dir == 0)
        return cur;
    if (mask != 0) {
        for (k = 1; k <= 12; ++k) {
            const int c = cur + dir * k;
            if (mask & PL_HB(wrap_pc(c)))
                return clamp_int(c, 0, 127);
        }
    }
    return clamp_int(cur + dir, 0, 127);
}

/* WP-117: Onset-Wait-for-Landing (S2). Aktiv nur in kurzen Bloecken
 * (< PL_HDEB_ONSET_MS), damit Einzelaufruf-Tests nie gegated werden. */
static int scale_onset_slope_wait(const PL_HarmonyState* st, int nearSc,
                                  float inputMidiF, float dtMs)
{
    if (st == NULL || dtMs >= PL_HDEB_ONSET_MS)
        return 0;
    if (st->onsetAgeMs >= PL_HONSET_MAX_WAIT_MS)
        return 0;
    if (fabsf(st->slopeCtMs) > PL_HSLOPE_ONSET_CT_MS)
        return 1;
    if (st->slopeCtMs < -PL_HSLOPE_VETO_CT_MS
        && (float)nearSc > inputMidiF - 0.15f)
        return 1;
    if (st->slopeCtMs > PL_HSLOPE_VETO_CT_MS
        && (float)nearSc < inputMidiF + 0.15f)
        return 1;
    return 0;
}

/* WP-117: Richtungs-Veto fuer ruhige/Legato-Noten (S2). Ein hoeherer
 * Nachbar wird nicht bestaetigt, waehrend die Tonhoehe faellt (und
 * umgekehrt). Ein echter Sprung laeuft in dieselbe Richtung und wird nie
 * vetoed. */
static int scale_slope_veto(const PL_HarmonyState* st, int locked, int cand,
                            float dtMs)
{
    if (st == NULL || dtMs >= PL_HDEB_ONSET_MS)
        return 0;
    if (cand > locked && st->slopeCtMs < -PL_HSLOPE_VETO_CT_MS)
        return 1;
    if (cand < locked && st->slopeCtMs > PL_HSLOPE_VETO_CT_MS)
        return 1;
    return 0;
}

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
 * 2x Alto, 2x Soprano. WP-116: auf 16 Spalten explizit gepolstert (Slots
 * 9..16 bleiben Off), damit -Wmissing-field-initializers sauber bleibt. */
static const uint8_t kChoirSlotMap[7][PL_HARMONY_MAX_CUSTOM_SLOTS] = {
    { PL_HSLOT_BASS, PL_HSLOT_TENOR, PL_HSLOT_ALTO, PL_HSLOT_SOPRANO,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_TENOR, PL_HSLOT_TENOR, PL_HSLOT_TENOR, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_ALTO, PL_HSLOT_ALTO, PL_HSLOT_ALTO, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_BASS, PL_HSLOT_BARITONE, PL_HSLOT_ALTO, PL_HSLOT_SOPRANO,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_BASS, PL_HSLOT_FOLLOW_LOW_3RD, PL_HSLOT_FOLLOW_HIGH_3RD,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF },
    { PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF },
    { PL_HSLOT_BASS, PL_HSLOT_BASS, PL_HSLOT_TENOR, PL_HSLOT_TENOR,
      PL_HSLOT_ALTO, PL_HSLOT_ALTO, PL_HSLOT_SOPRANO, PL_HSLOT_SOPRANO,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
      PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF }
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
        st->smoothInterval[v] = 0.0f;
        st->smoothIntervalValid[v] = 0u;
    }
    st->slowDrift = 0.0f;
    st->smoothLockedMidi = -1.0f;
    st->onsetAgeMs = 0.0f;
    st->prevInputMidi = 0.0f;
    st->hasPrevInput = 0;
    st->slopeCtMs = 0.0f;
    st->prevGridMask = 0;
    st->prevBassPc = -1;
    /* WP-102. */
    st->choirAnchorNote = -1;
    st->choirPrevAnchorUsed = -1;
    st->choirCandNote = -1;
    st->choirCandAgeMs = 0.0f;
    st->choirVibSmooth = 0.0f;
    st->choirLeadEma = 0.0f;
    st->choirAnchorInit = 0;
    st->dpHasSolved = 0;
    st->dpLastMask = 0;
    st->dpLastRootPc = -1;
    st->dpLastBassPc = -1;
    st->dpLastExplicitBass = 0;
    st->dpLastVoicing = -1;
    memset(st->dpLastCustomSlots, 0, sizeof(st->dpLastCustomSlots));
    st->dpLastAvoidLead = 0;
    st->dpLastMotionPct = -1.0f;
    st->dpLastMaxVoices = -1;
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

/*
 * WP-102: Vibrato-/Schiefgesang-fester Lead-Anker. Rueckgabe 1, wenn der
 * Anker sich (neu) festgelegt hat und die Choir-Ziele neu geloest werden
 * muessen.
 */
static int choir_anchor_update(PL_HarmonyState* st, float inputMidiF,
                               float dtMs, int voiced, uint16_t scaleMask)
{
    int q, jump;
    float diff, vibDiff, alpha;

    if (st == NULL)
        return 0;
    if (!voiced) {
        /* Stimmlos: Anker, Vibrato-Filter und Melodie-Zentrum einfrieren. */
        st->choirCandNote = -1;
        st->choirCandAgeMs = 0.0f;
        return 0;
    }

    /* MIDI Chord (scaleMask == 0): exakt der bisherige chromatische Pfad,
     * 100 % bit-identisch. */
    if (scaleMask == 0) {
        if (!st->choirAnchorInit) {
            q = clamp_int((int)lroundf(inputMidiF), 0, 127);
            if (dtMs >= PL_HDEB_ONSET_MS) {
                st->choirAnchorNote = q;
                st->choirPrevAnchorUsed = q;
                st->choirVibSmooth = inputMidiF;
                st->choirLeadEma = (float)q;
                st->choirAnchorInit = 1;
                st->choirCandNote = -1;
                st->choirCandAgeMs = 0.0f;
                return 1;
            }
            if (q == st->choirCandNote)
                st->choirCandAgeMs += dtMs;
            else {
                st->choirCandNote = q;
                st->choirCandAgeMs = dtMs;
            }
            if (st->choirCandAgeMs >= PL_HDEB_ONSET_MS) {
                st->choirAnchorNote = q;
                st->choirPrevAnchorUsed = q;
                st->choirVibSmooth = inputMidiF;
                st->choirLeadEma = (float)q;
                st->choirAnchorInit = 1;
                st->choirCandNote = -1;
                st->choirCandAgeMs = 0.0f;
                return 1;
            }
            return 0;
        }

        if (st->choirAnchorNote < 0) {
            st->choirAnchorNote = clamp_int((int)lroundf(inputMidiF), 0, 127);
            st->choirVibSmooth = inputMidiF;
            st->choirLeadEma = (float)st->choirAnchorNote;
            return 1;
        }

        /* Langsames Melodie-Zentrum (Choir Motion) und Vibrato-Tiefpass. */
        if (dtMs > 0.0f) {
            alpha = 1.0f - expf(-(dtMs * 0.001f) / PL_CHOIR_EMA_TAU_SEC);
            st->choirLeadEma += alpha * (inputMidiF - st->choirLeadEma);
            alpha = 1.0f - expf(-dtMs / PL_CHOIR_VIB_TAU_MS);
            st->choirVibSmooth += alpha * (inputMidiF - st->choirVibSmooth);
        }

        diff = inputMidiF - (float)st->choirAnchorNote;
        if (fabsf(diff) >= 1.65f) {
            /* Echte Schritte/Spruenge: direkt auf der Rohhoehe bestaetigen. */
            float needMs;
            q = clamp_int((int)lroundf(inputMidiF), 0, 127);
            jump = (q >= st->choirAnchorNote) ? (q - st->choirAnchorNote)
                                              : (st->choirAnchorNote - q);
            needMs = (jump >= 3) ? PL_CHOIR_LEAP_CONFIRM_MS
                                 : PL_CHOIR_MED_CONFIRM_MS;
            if (q == st->choirCandNote
                || (st->choirCandNote >= 0
                    && fabsf(inputMidiF - (float)st->choirCandNote) <= 0.55f))
                st->choirCandAgeMs += dtMs;
            else {
                st->choirCandNote = q;
                st->choirCandAgeMs = dtMs;
            }
            if (st->choirCandAgeMs >= needMs) {
                st->choirAnchorNote = st->choirCandNote;
                st->choirVibSmooth = inputMidiF;
                st->choirCandNote = -1;
                st->choirCandAgeMs = 0.0f;
                return 1;
            }
            return 0;
        }

        /* Vibrato-sichere 1-Halbton-Nachbarschaft. */
        vibDiff = fabsf(st->choirVibSmooth - (float)st->choirAnchorNote);
        if (vibDiff <= PL_CHOIR_DEADBAND_SEMIS) {
            st->choirCandNote = -1;
            st->choirCandAgeMs = 0.0f;
            return 0;
        }
        q = clamp_int((int)lroundf(st->choirVibSmooth), 0, 127);
        if (q == st->choirAnchorNote) {
            st->choirCandNote = -1;
            st->choirCandAgeMs = 0.0f;
            return 0;
        }
        if (q == st->choirCandNote)
            st->choirCandAgeMs += dtMs;
        else {
            st->choirCandNote = q;
            st->choirCandAgeMs = dtMs;
        }
        if (st->choirCandAgeMs >= PL_CHOIR_SMALL_CONFIRM_MS) {
            st->choirAnchorNote = q;
            st->choirCandNote = -1;
            st->choirCandAgeMs = 0.0f;
            return 1;
        }
        return 0;
    }

    /* WP-117: Scale-Modus mit direktem Voronoi/Intervall-Tracking. */
    if (st->choirAnchorInit && st->choirAnchorNote >= 0
        && !(scaleMask & PL_HB(wrap_pc(st->choirAnchorNote)))) {
        const int ns = nearest_scale_note((float)st->choirAnchorNote,
                                          scaleMask);
        if (ns != st->choirAnchorNote) {
            st->choirAnchorNote = ns;
            st->choirPrevAnchorUsed = ns;
            st->choirCandNote = -1;
            st->choirCandAgeMs = 0.0f;
            return 1;
        }
    }

    if (!st->choirAnchorInit) {
        int onsetWait;
        q = nearest_scale_note(inputMidiF, scaleMask);
        onsetWait = scale_onset_slope_wait(st, q, inputMidiF, dtMs);
        if (dtMs >= PL_HDEB_ONSET_MS) {
            st->choirAnchorNote = q;
            st->choirPrevAnchorUsed = q;
            st->choirVibSmooth = inputMidiF;
            st->choirLeadEma = (float)q;
            st->choirAnchorInit = 1;
            st->choirCandNote = -1;
            st->choirCandAgeMs = 0.0f;
            return 1;
        }
        if (q == st->choirCandNote) {
            if (!onsetWait)
                st->choirCandAgeMs += dtMs;
        } else {
            st->choirCandNote = q;
            st->choirCandAgeMs = onsetWait ? 0.0f : dtMs;
        }
        if ((!onsetWait && st->choirCandAgeMs >= PL_HDEB_ONSET_MS)
            || (dtMs < PL_HDEB_ONSET_MS
                && st->onsetAgeMs >= PL_HONSET_MAX_WAIT_MS)) {
            const int lock = (st->onsetAgeMs >= PL_HONSET_MAX_WAIT_MS
                              && st->choirCandNote >= 0)
                ? st->choirCandNote : q;
            st->choirAnchorNote = lock;
            st->choirPrevAnchorUsed = lock;
            st->choirVibSmooth = inputMidiF;
            st->choirLeadEma = (float)lock;
            st->choirAnchorInit = 1;
            st->choirCandNote = -1;
            st->choirCandAgeMs = 0.0f;
            return 1;
        }
        return 0;
    }

    if (st->choirAnchorNote < 0) {
        st->choirAnchorNote = nearest_scale_note(inputMidiF, scaleMask);
        st->choirVibSmooth = inputMidiF;
        st->choirLeadEma = (float)st->choirAnchorNote;
        return 1;
    }

    /* Langsames Melodie-Zentrum (Choir Motion) und Vibrato-Tiefpass. */
    if (dtMs > 0.0f) {
        alpha = 1.0f - expf(-(dtMs * 0.001f) / PL_CHOIR_EMA_TAU_SEC);
        st->choirLeadEma += alpha * (inputMidiF - st->choirLeadEma);
        alpha = 1.0f - expf(-dtMs / PL_CHOIR_VIB_TAU_MS);
        st->choirVibSmooth += alpha * (inputMidiF - st->choirVibSmooth);
    }

    {
        const int upN = scale_neighbor(st->choirAnchorNote, scaleMask, +1);
        const int dnN = scale_neighbor(st->choirAnchorNote, scaleMask, -1);
        const float upGap = (float)((upN > st->choirAnchorNote)
                                    ? (upN - st->choirAnchorNote) : 1);
        const float dnGap = (float)((st->choirAnchorNote > dnN)
                                    ? (st->choirAnchorNote - dnN) : 1);
        const float upThresh = (float)st->choirAnchorNote
            + PL_HCHOIR_SCALE_HYST_FRAC * upGap;
        const float dnThresh = (float)st->choirAnchorNote
            - PL_HCHOIR_SCALE_HYST_FRAC * dnGap;

        diff = inputMidiF - (float)st->choirAnchorNote;
        if (fabsf(diff) >= 1.65f) {
            float needMs;
            q = nearest_scale_note(inputMidiF, scaleMask);
            if (q == st->choirAnchorNote)
                q = (diff > 0.0f) ? upN : dnN;
            jump = (q >= st->choirAnchorNote) ? (q - st->choirAnchorNote)
                                              : (st->choirAnchorNote - q);
            needMs = (jump >= 3) ? PL_CHOIR_LEAP_CONFIRM_MS
                                 : PL_CHOIR_MED_CONFIRM_MS;
            if (scale_slope_veto(st, st->choirAnchorNote, q, dtMs)) {
                st->choirCandNote = q;
                st->choirCandAgeMs = 0.0f;
                return 0;
            }
            if (q == st->choirCandNote
                || (st->choirCandNote >= 0
                    && fabsf(inputMidiF - (float)st->choirCandNote) <= 0.55f))
                st->choirCandAgeMs += dtMs;
            else {
                st->choirCandNote = q;
                st->choirCandAgeMs = dtMs;
            }
            if (st->choirCandAgeMs >= needMs
                || (st->onsetPending
                    && st->onsetAgeMs >= PL_HONSET_MAX_WAIT_MS
                    && st->choirCandNote >= 0)) {
                st->choirAnchorNote = st->choirCandNote;
                st->choirVibSmooth = inputMidiF;
                st->choirCandNote = -1;
                st->choirCandAgeMs = 0.0f;
                return 1;
            }
            return 0;
        }

        /* Kleine Schritte: Choir-Voronoi-Zone mit 70-%-Hysterese. */
        if (st->choirVibSmooth <= upThresh
            && st->choirVibSmooth >= dnThresh) {
            st->choirCandNote = -1;
            st->choirCandAgeMs = 0.0f;
            return 0;
        }
        q = nearest_scale_note(st->choirVibSmooth, scaleMask);
        if (q == st->choirAnchorNote)
            q = (st->choirVibSmooth > (float)st->choirAnchorNote)
                ? upN : dnN;
        if (scale_slope_veto(st, st->choirAnchorNote, q, dtMs)) {
            st->choirCandNote = q;
            st->choirCandAgeMs = 0.0f;
            return 0;
        }
        if (q == st->choirCandNote)
            st->choirCandAgeMs += dtMs;
        else {
            st->choirCandNote = q;
            st->choirCandAgeMs = dtMs;
        }
        if (st->choirCandAgeMs >= PL_CHOIR_SMALL_CONFIRM_MS
            || (st->onsetPending
                && st->onsetAgeMs >= PL_HONSET_MAX_WAIT_MS
                && st->choirCandNote >= 0)) {
            st->choirAnchorNote = q;
            st->choirCandNote = -1;
            st->choirCandAgeMs = 0.0f;
            return 1;
        }
        return 0;
    }
}

/* Bit-Index der Pitch-Class im Akkord-Prioritaetsgitter (-1 = nicht drin). */
static int chord_pc_bit(const int* pcOrder, int M, int pc)
{
    int b;
    for (b = 0; b < M; ++b)
        if (pcOrder[b] == wrap_pc(pc))
            return b;
    return -1;
}

static float chord_tone_penalty(int iv, int quality)
{
    if (iv == 4 || iv == 3) return 28.0f;            /* Dur-/Mollterz */
    if (iv == 5) return 24.0f;                       /* sus4 */
    if (iv == 2 && quality == PL_CHORD_SUS2) return 24.0f; /* sus2 */
    if (iv == 0) return 20.0f;                       /* Grundton */
    if (iv == 11 || iv == 10) return 18.0f;          /* 7. */
    if (iv == 9 && quality == PL_CHORD_DIM7) return 18.0f;
    if (iv == 6 || iv == 8) return 18.0f;            /* alterierte 5. */
    if (iv == 9) return 14.0f;                       /* 6. */
    if (iv == 2) return 12.0f;                       /* 9. */
    if (iv == 7) return 7.0f;                        /* reine 5. */
    return 6.0f;
}

/* WP-102: Register- und Follow-Ziele mit Bitmask-DP-Voice-Leading. */
static void resolve_choir_targets(PL_HarmonyState* st, int locked,
                                  const PL_HarmonyConfig* cfg,
                                  PL_HarmonyResult* out)
{
    uint8_t slots[PL_MAX_VOICES];
    int slotCount = 0;
    const int maxV = clamp_int(cfg->maxVoices, 0, PL_MAX_VOICES);
    const int vi = clamp_int((int)cfg->voicing, 0, PL_HVOICE_COUNT - 1);
    uint16_t voiceMask = cfg->gridMask;
    int voiceRootPc = (cfg->rootPc >= 0) ? cfg->rootPc : 0;
    int voiceBassPc = cfg->bassPc;
    int v, i;

    /* DP-Eingaben. */
    int regIds[PL_VL_MAX_REG], origSlots[PL_VL_MAX_REG], prevNotes[PL_VL_MAX_REG];
    float slotCenters[PL_VL_MAX_REG];
    int wLos[PL_VL_MAX_REG], wHis[PL_VL_MAX_REG];
    int cands[PL_VL_MAX_REG][PL_VL_MAX_CANDS];
    int nc[PL_VL_MAX_REG];
    int R = 0;
    int pcOrder[5];
    float missPen[5];
    int M = 0;
    const float m = clamp_f(cfg->motionPct * 0.01f, 0.0f, 1.0f);
    int anchor = (st != NULL && st->choirAnchorNote >= 0)
        ? st->choirAnchorNote : locked;
    int prevAnchorUsed = (st != NULL) ? st->choirPrevAnchorUsed : -1;
    const float leadEma = (st != NULL) ? st->choirLeadEma : (float)anchor;
    float leadOffset = clamp_f((float)anchor - leadEma, -9.0f, 9.0f);
    float leadStep = (prevAnchorUsed >= 0)
        ? clamp_f((float)(anchor - prevAnchorUsed), -12.0f, 12.0f) : 0.0f;
    const int hasMelMotion = (fabsf(leadOffset) > 0.5f
                              || fabsf(leadStep) > 0.5f);
    const int chordChanged = (st == NULL || !st->dpHasSolved
        || st->dpLastMask != cfg->gridMask
        || st->dpLastRootPc != cfg->rootPc
        || st->dpLastBassPc != cfg->bassPc
        || st->dpLastExplicitBass != cfg->explicitBass);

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

    if (cfg->isChordGrid == 0 && slotCount > 0) {
        implied_scale_triad(anchor, cfg->gridMask, &voiceRootPc, &voiceMask);
        voiceBassPc = voiceRootPc;
    }

    /* Register-Slots sammeln, Doppelbelegung staffeln. */
    {
        int dupTotal[5] = { 0, 0, 0, 0, 0 };
        int dupCursor[5] = { 0, 0, 0, 0, 0 };
        for (v = 0; v < slotCount; ++v) {
            const int r = register_index_for_slot(slots[v]);
            if (r >= 0)
                ++dupTotal[r];
        }
        for (v = 0; v < slotCount; ++v) {
            const int r = register_index_for_slot(slots[v]);
            if (r < 0)
                continue;
            if (R < PL_VL_MAX_REG) {
                float frac = 0.0f;
                if (dupTotal[r] > 1)
                    frac = ((float)dupCursor[r] / (float)(dupTotal[r] - 1))
                           - 0.5f;
                regIds[R] = r;
                origSlots[R] = v;
                slotCenters[R] = kRegisters[r].center
                    + frac * ((r == 0) ? 11.0f : 7.0f);
                prevNotes[R] = (st != NULL) ? st->prevVoiceMidi[v] : -1;
                ++R;
            }
            ++dupCursor[r];
        }
        /* Aufsteigend nach (Register, Original-Slot) sortieren. */
        for (i = 1; i < R; ++i) {
            int j = i;
            while (j > 0 && (regIds[j - 1] > regIds[j]
                   || (regIds[j - 1] == regIds[j]
                       && origSlots[j - 1] > origSlots[j]))) {
                int ti = regIds[j]; regIds[j] = regIds[j - 1]; regIds[j - 1] = ti;
                ti = origSlots[j]; origSlots[j] = origSlots[j - 1]; origSlots[j - 1] = ti;
                { float tf = slotCenters[j]; slotCenters[j] = slotCenters[j - 1]; slotCenters[j - 1] = tf; }
                ti = prevNotes[j]; prevNotes[j] = prevNotes[j - 1]; prevNotes[j - 1] = ti;
                --j;
            }
        }
    }

    /* Akkord-Prioritaetsgitter (max. 5 Bits). */
    {
        int pcs[12], pens[12], nPc = 0, b;
        for (i = 0; i < 12; ++i) {
            const int pc = wrap_pc(i);
            int iv;
            if (!(voiceMask & PL_HB(pc)))
                continue;
            iv = wrap_pc(pc - voiceRootPc);
            pcs[nPc] = pc;
            pens[nPc] = (cfg->chordQuality == PL_CHORD_CUSTOM)
                ? 15 : (int)chord_tone_penalty(iv, cfg->chordQuality);
            ++nPc;
        }
        M = (nPc < 5) ? nPc : 5;
        for (b = 0; b < M; ++b) {
            int best = b, k;
            for (k = b + 1; k < nPc; ++k) {
                if (pens[k] > pens[best]
                    || (pens[k] == pens[best] && pcs[k] < pcs[best]))
                    best = k;
            }
            {
                int tp = pcs[b]; pcs[b] = pcs[best]; pcs[best] = tp;
                tp = pens[b]; pens[b] = pens[best]; pens[best] = tp;
            }
            pcOrder[b] = pcs[b];
            missPen[b] = (float)pens[b];
        }
    }

    /* Kandidaten je Register sammeln. */
    for (i = 0; i < R; ++i) {
        const PL_RegisterSpec* rs = &kRegisters[regIds[i]];
        int c, n = 0;
        register_window(rs->lo, rs->hi, anchor, &wLos[i], &wHis[i]);
        for (c = wLos[i]; c <= wHis[i] && n < PL_VL_MAX_CANDS; ++c)
            if (voiceMask == 0 || (voiceMask & PL_HB(wrap_pc(c))))
                cands[i][n++] = c;
        if (n == 0) {
            const int ci = clamp_int((int)(slotCenters[i] + 0.5f), 12, 108);
            int rad;
            for (rad = 0; rad <= 48 && n == 0; ++rad) {
                for (c = ci - rad; c <= ci + rad && n < PL_VL_MAX_CANDS; ++c) {
                    if (c < 12 || c > 108)
                        continue;
                    if (voiceMask == 0 || (voiceMask & PL_HB(wrap_pc(c))))
                        cands[i][n++] = c;
                }
            }
            if (n == 0) {
                cands[i][0] = ci;
                n = 1;
            }
        }
        nc[i] = n;
    }

    if (R > 0) {
        float dpPrev[PL_VL_MAX_CANDS][PL_VL_MAX_BITS];
        float dpCurr[PL_VL_MAX_CANDS][PL_VL_MAX_BITS];
        uint8_t btCand[PL_VL_MAX_REG][PL_VL_MAX_CANDS][PL_VL_MAX_BITS];
        uint8_t btMask[PL_VL_MAX_REG][PL_VL_MAX_CANDS][PL_VL_MAX_BITS];
        int nMask = (M > 0) ? (1 << M) : 1;
        memset(btCand, 0, sizeof(btCand));
        memset(btMask, 0, sizeof(btMask));
        int initMask = 0;
        int cb, cc, cm;
        int finalC = -1, finalM = -1;
        float bestTotal = PL_VL_INF;
        int notesOut[PL_VL_MAX_REG];

        if (cfg->avoidLead != 0 && anchor >= 0 && M > 0) {
            cb = chord_pc_bit(pcOrder, M, wrap_pc(anchor));
            if (cb >= 0)
                initMask = 1 << cb;
        }

        for (cc = 0; cc < PL_VL_MAX_CANDS; ++cc)
            for (cm = 0; cm < PL_VL_MAX_BITS; ++cm)
                dpPrev[cc][cm] = PL_VL_INF;

        for (cc = 0; cc < nc[0]; ++cc) {
            const int p = cands[0][cc];
            const int bit = (M > 0)
                ? chord_pc_bit(pcOrder, M, wrap_pc(p)) : -1;
            const int mask = initMask | ((bit >= 0) ? (1 << bit) : 0);
            float u = 0.0f;
            const PL_RegisterSpec* rs = &kRegisters[regIds[0]];
            const float ud = (float)p - slotCenters[0];

            if (prevNotes[0] >= 0) {
                float d = (float)(p - prevNotes[0]);
                u += (1.0f - 0.75f * m) * rs->vlScale * d * d;
                if (p != prevNotes[0])
                    u += (1.0f - 0.55f * m) * 2.0f;
            } else if (regIds[0] != 0) {
                /* Erster Lock der Oberstimmen: von unten aufbauen. Der Bass
                 * bleibt frei, damit die Doppelbass-Oktave (H26) moeglich ist. */
                u += 0.5f * (float)(p - wLos[0]);
            }
            if (m > 0.001f && anchor >= 0 && hasMelMotion) {
                float raw = (!chordChanged && prevNotes[0] >= 0)
                    ? (0.65f * ((float)prevNotes[0] + leadStep)
                       + 0.35f * (slotCenters[0] + leadOffset))
                    : (slotCenters[0] + leadOffset);
                const float melTarget = clamp_f(raw, (float)wLos[0],
                                                (float)wHis[0]);
                const float md = (float)p - melTarget;
                u += m * 1.2f * rs->motionScale * md * md;
                if (regIds[0] == 0 && !cfg->explicitBass
                    && prevNotes[0] >= 0 && fabsf(leadStep) >= 2.0f) {
                    const int dpv = p - prevNotes[0];
                    if (dpv * (int)leadStep < 0
                        && (dpv < 0 ? -dpv : dpv) <= 5)
                        u -= 2.5f * m;
                }
            }
            {
                const float x = ud / rs->halfSpan;
                u += 3.5f * (0.3f * x * x + 0.7f * x * x * x * x);
            }
            if (regIds[0] == 0) {
                const int expPc = (cfg->explicitBass && voiceBassPc >= 0)
                    ? voiceBassPc
                    : ((voiceRootPc >= 0) ? voiceRootPc : voiceBassPc);
                if (expPc >= 0 && wrap_pc(p) != wrap_pc(expPc))
                    u += cfg->explicitBass ? 22.0f : 18.0f;
            }
            if (cfg->avoidLead != 0 && anchor >= 0) {
                const int dl = (p >= anchor) ? (p - anchor) : (anchor - p);
                if (dl == 0) u += 24.0f;
                else if (dl == 1) u += 10.0f;
            }
            if (u < dpPrev[cc][mask])
                dpPrev[cc][mask] = u;
        }

        for (i = 0; i < R - 1; ++i) {
            const int rn = i + 1;
            const PL_RegisterSpec* rs = &kRegisters[regIds[rn]];
            for (cc = 0; cc < PL_VL_MAX_CANDS; ++cc)
                for (cm = 0; cm < PL_VL_MAX_BITS; ++cm)
                    dpCurr[cc][cm] = PL_VL_INF;
            for (cb = 0; cb < nc[i]; ++cb) {
                const int pLow = cands[i][cb];
                const int pLowPrev = prevNotes[i];
                for (cm = 0; cm < nMask; ++cm) {
                    const float base = dpPrev[cb][cm];
                    int c2;
                    if (base >= PL_VL_INF)
                        continue;
                    for (c2 = 0; c2 < nc[rn]; ++c2) {
                        const int pHigh = cands[rn][c2];
                        const int bit = (M > 0)
                            ? chord_pc_bit(pcOrder, M, wrap_pc(pHigh)) : -1;
                        const int mNew = cm | ((bit >= 0) ? (1 << bit) : 0);
                        float u = 0.0f;
                        float total;
                        const int gap = pHigh - pLow;
                        const float ud = (float)pHigh - slotCenters[rn];

                        if (prevNotes[rn] >= 0) {
                            const float d = (float)(pHigh - prevNotes[rn]);
                            u += (1.0f - 0.75f * m) * rs->vlScale * d * d;
                            if (pHigh != prevNotes[rn])
                                u += (1.0f - 0.55f * m) * 2.0f;
                        } else if (regIds[rn] != 0) {
                            u += 0.5f * (float)(pHigh - wLos[rn]);
                        }
                        if (m > 0.001f && anchor >= 0 && hasMelMotion) {
                            float raw = (!chordChanged && prevNotes[rn] >= 0)
                                ? (0.65f * ((float)prevNotes[rn] + leadStep)
                                   + 0.35f * (slotCenters[rn] + leadOffset))
                                : (slotCenters[rn] + leadOffset);
                            const float melTarget = clamp_f(raw,
                                (float)wLos[rn], (float)wHis[rn]);
                            const float md = (float)pHigh - melTarget;
                            u += m * 1.2f * rs->motionScale * md * md;
                            if (regIds[rn] == 0 && !cfg->explicitBass
                                && prevNotes[rn] >= 0
                                && fabsf(leadStep) >= 2.0f) {
                                const int dpv = pHigh - prevNotes[rn];
                                if (dpv * (int)leadStep < 0
                                    && (dpv < 0 ? -dpv : dpv) <= 5)
                                    u -= 2.5f * m;
                            }
                        }
                        {
                            const float x = ud / rs->halfSpan;
                            u += 3.5f * (0.3f * x * x + 0.7f * x * x * x * x);
                        }
                        if (regIds[rn] == 0) {
                            const int expPc = (cfg->explicitBass
                                               && voiceBassPc >= 0)
                                ? voiceBassPc
                                : ((voiceRootPc >= 0) ? voiceRootPc
                                                      : voiceBassPc);
                            if (expPc >= 0 && wrap_pc(pHigh) != wrap_pc(expPc))
                                u += cfg->explicitBass ? 22.0f : 18.0f;
                        }
                        if (cfg->avoidLead != 0 && anchor >= 0) {
                            const int dl = (pHigh >= anchor)
                                ? (pHigh - anchor) : (anchor - pHigh);
                            if (dl == 0) u += 24.0f;
                            else if (dl == 1) u += 10.0f;
                        }

                        /* Paarweise Kosten. */
                        {
                            float pw = 0.0f;
                            if (gap < 0)
                                pw += 35.0f + 4.0f * (float)(-gap);
                            if (regIds[i] == 0 && regIds[rn] == 0) {
                                if (gap == 12) pw -= 12.0f;
                                else if (gap == 0) pw += 4.5f;
                                else if (gap >= 1 && gap < 7) pw += 28.0f;
                                else if (gap >= 7) pw += 8.0f;
                            } else {
                                const int sameUpper = (regIds[i] == regIds[rn]
                                                       && regIds[rn] >= 1);
                                if (gap == 0)
                                    pw += sameUpper ? 7.5f : 5.5f;
                                else if (gap == 1)
                                    pw += 9.0f;
                                else {
                                    if (pLow < 52 && gap > 0 && gap < 5)
                                        pw += 4.0f * (float)(5 - gap);
                                    else if (pLow < 57 && gap > 0 && gap < 3)
                                        pw += 3.0f * (float)(3 - gap);
                                }
                                if (regIds[i] >= 1 && gap > 12)
                                    pw += 2.5f * (float)(gap - 12);
                                else if (regIds[i] == 0 && gap > 19)
                                    pw += 1.5f * (float)(gap - 19);
                                if (pLowPrev >= 0 && prevNotes[rn] >= 0
                                    && gap >= 0) {
                                    const int sl = pLow - pLowPrev;
                                    const int sh = pHigh - prevNotes[rn];
                                    const int prevGap = prevNotes[rn] - pLowPrev;
                                    if (sl != 0 && sh != 0 && sl * sh > 0
                                        && (gap % 12 == 0 || gap % 12 == 7)
                                        && prevGap % 12 == gap % 12)
                                        pw += 2.5f;
                                }
                            }
                            total = base + u + pw;
                        }

                        if (total < dpCurr[c2][mNew] - 1e-5f) {
                            dpCurr[c2][mNew] = total;
                            btCand[rn][c2][mNew] = (uint8_t)cb;
                            btMask[rn][c2][mNew] = (uint8_t)cm;
                        }
                    }
                }
            }
            for (cc = 0; cc < PL_VL_MAX_CANDS; ++cc)
                for (cm = 0; cm < PL_VL_MAX_BITS; ++cm)
                    dpPrev[cc][cm] = dpCurr[cc][cm];
        }

        /* Terminal: fehlende Akkordtoene bestrafen, bestes Ende waehlen. */
        for (cc = 0; cc < nc[R - 1]; ++cc) {
            for (cm = 0; cm < nMask; ++cm) {
                float total;
                int b;
                if (dpPrev[cc][cm] >= PL_VL_INF)
                    continue;
                total = dpPrev[cc][cm];
                for (b = 0; b < M; ++b)
                    if (!(cm & (1 << b)))
                        total += missPen[b];
                if (total < bestTotal - 1e-5f) {
                    bestTotal = total;
                    finalC = cc;
                    finalM = cm;
                }
            }
        }
        /* Audit D5: ohne gueltiges Terminal (leere/extreme Kandidaten) sicher
         * auf den ersten Kandidaten jedes Registers fallen; sonst Rueckver-
         * folgung mit Bereichspruefung gegen uninitialisierten Stack-Speicher. */
        if (finalC < 0) {
            for (i = 0; i < R; ++i)
                notesOut[i] = cands[i][0];
        } else {
            int curC = finalC, curM = finalM;
            notesOut[R - 1] = cands[R - 1][curC];
            for (i = R - 1; i > 0; --i) {
                int pC = (int)btCand[i][curC][curM];
                int pM = (int)btMask[i][curC][curM];
                if (pC < 0 || pC >= nc[i - 1]) pC = 0;
                if (pM < 0 || pM >= nMask)     pM = 0;
                notesOut[i - 1] = cands[i - 1][pC];
                curC = pC;
                curM = pM;
            }
        }

        for (i = 0; i < R; ++i) {
            const int os = origSlots[i];
            notesOut[i] = clamp_int(notesOut[i], 12, 108);
            out->targetMidi[os] = notesOut[i];
            out->role[os] = kRegisters[regIds[i]].role;
            if (st != NULL)
                st->prevVoiceMidi[os] = notesOut[i];
        }
        if (st != NULL)
            st->choirPrevAnchorUsed = anchor;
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
        if (st != NULL)
            st->prevVoiceMidi[v] = target;
    }
}

/*
 * WP-81d / WP-116: mittig verankerte, rollen-gruppierte Chor-Stereo-Position.
 *
 * Der Bass bleibt in der Mitte; bei zwei Baessen steht er eng gegenlaeufig
 * (+-0.15), bei mehr Baessen paarweise gestaffelt 0.08..0.15, ein ungerader
 * Rest mittig. Die Oberstimmen werden nach Rolle gruppiert (Baritone, Tenor,
 * Alto, Soprano, Follow-Rollen in erster Auftretens-Reihenfolge): gleiche
 * Rollen bilden zuerst symmetrische L/R-Paare; uebrige Einzelstimmen werden
 * untereinander gepaart, die letzte ungerade Einzelstimme bleibt mittig.
 * Alle Paare faechern sich von innen nach aussen auf (0.55..1.0 mit Center
 * bzw. 0.45..1.0 ohne, Einzelpaar 0.90/1.0). Alle Werte sind Einheitsbereich,
 * die Poly-Engine skaliert mit `Stereo Spread`.
 */
static void compute_harmony_pans(PL_HarmonyResult* out)
{
    int bassPos[PL_MAX_VOICES];
    int pairL[PL_MAX_VOICES];
    int pairR[PL_MAX_VOICES];
    int singles[PL_MAX_VOICES];
    uint8_t seenRole[PL_MAX_VOICES];
    int nBass = 0, nPairs = 0, nSing = 0, nRoles = 0;
    int hasCenter = 0;
    int v, i, k, p;

    for (v = 0; v < PL_MAX_VOICES; ++v)
        out->pan[v] = 0.0f;

    /* Step 1: Bass voices, symmetric pairs + optional center. */
    for (v = 0; v < out->nVoices && v < PL_MAX_VOICES; ++v)
        if (out->role[v] == PL_HROLE_BASS)
            bassPos[nBass++] = v;
    if (nBass == 1) {
        out->pan[bassPos[0]] = 0.0f;
    } else if (nBass >= 2) {
        const int nBPairs = nBass / 2;
        for (p = 0; p < nBPairs; ++p) {
            const float w = (nBPairs == 1)
                ? 0.15f
                : (0.08f + 0.07f * (float)p / (float)(nBPairs - 1));
            out->pan[bassPos[2 * p]]     = -w;
            out->pan[bassPos[2 * p + 1]] =  w;
        }
        if ((nBass % 2) == 1)
            out->pan[bassPos[nBass - 1]] = 0.0f;
    }

    /* Step 2: non-Bass voices grouped by role, first-appearance order. */
    for (v = 0; v < out->nVoices && v < PL_MAX_VOICES; ++v) {
        int rv[PL_MAX_VOICES];
        int cnt = 0;
        const uint8_t role = out->role[v];
        int seen = 0;
        if (role == PL_HROLE_BASS)
            continue;
        for (i = 0; i < nRoles; ++i) {
            if (seenRole[i] == role) {
                seen = 1;
                break;
            }
        }
        if (seen)
            continue;
        if (nRoles < PL_MAX_VOICES)
            seenRole[nRoles++] = role;
        for (i = 0; i < out->nVoices && i < PL_MAX_VOICES; ++i) {
            if (out->role[i] == role)
                rv[cnt++] = i;
        }
        for (k = 0; k < cnt / 2; ++k) {
            pairL[nPairs] = rv[2 * k];
            pairR[nPairs] = rv[2 * k + 1];
            ++nPairs;
        }
        if ((cnt % 2) == 1)
            singles[nSing++] = rv[cnt - 1];
    }

    /* Pair up remaining singletons across roles; last odd one stays center. */
    for (k = 0; k < nSing / 2; ++k) {
        pairL[nPairs] = singles[2 * k];
        pairR[nPairs] = singles[2 * k + 1];
        ++nPairs;
    }
    hasCenter = ((nSing % 2) == 1);
    if (hasCenter)
        out->pan[singles[nSing - 1]] = 0.0f;

    /* Fan out all pairs, widest pair outside (or innermost 0.90 with center). */
    for (p = 0; p < nPairs; ++p) {
        float w;
        if (nPairs == 1)
            w = hasCenter ? 0.90f : 1.0f;
        else
            w = hasCenter
                ? (0.55f + 0.45f * (float)p / (float)(nPairs - 1))
                : (0.45f + 0.55f * (float)p / (float)(nPairs - 1));
        out->pan[pairL[p]] = -w;
        out->pan[pairR[p]] =  w;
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
                               int wasOnsetCommit, PL_HarmonyResult* out)
{
    float dev, devAfterPull, keptDev, snap01, smoothLocked;
    float relDrift = 0.0f;
    const int doSnap = (cfg->portamentoMode < 0) || !(cfg->glideMs > 0.0f)
                       || (snapNow != 0);
    const float effTargetGlideMs = doSnap ? 0.0f : cfg->glideMs;
    const int scaleRelative = (st != NULL && cfg->isChordGrid == 0
                               && !is_choir_voicing(cfg->voicing)) ? 1 : 0;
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
            relDrift = 0.0f;
        } else {
            st->slowDrift += (dev - st->slowDrift) * alpha;
            devAfterPull = dev - st->slowDrift;
            relDrift = st->slowDrift;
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
        if (scaleRelative && snap01 < 0.995f) {
            /* WP-117 S3: Kontinuierliches relatives Interval-Tracking fuer
             * Scale non-Choir. Bei Pitch Snap = 100 % bleibt der alte Pfad
             * unten bit-identisch. */
            const float targetIv = (float)(out->targetMidi[v] - locked);
            if (st->smoothIntervalValid[v] == 0u || dtMs <= 0.0f
                || dtMs >= 50.0f || (wasOnsetCommit && doSnap)) {
                st->smoothInterval[v] = targetIv;
                st->smoothIntervalValid[v] = 1u;
            } else if (freezeDev == 0) {
                const float ivGlideMs = (effTargetGlideMs
                                         > PL_HINTERVAL_GLIDE_MS)
                    ? effTargetGlideMs : PL_HINTERVAL_GLIDE_MS;
                const float aIv = 1.0f - expf(-dtMs / ivGlideMs);
                st->smoothInterval[v] += (targetIv - st->smoothInterval[v])
                    * aIv;
            }
            {
                const float quantSemis = smooth - inputMidiF;
                const float relSemis = st->smoothInterval[v]
                    - ((freezeDev != 0) ? 0.0f : relDrift);
                semis = snap01 * quantSemis + (1.0f - snap01) * relSemis;
            }
        } else {
            semis = (smooth - inputMidiF) + keptDev;
        }
        f = powf(2.0f, semis / 12.0f);
        if (!isfinite(f))
            f = 1.0f;
        if (f < 0.125f) f = 0.125f;
        if (f > 16.0f)  f = 16.0f;
        out->factor[v] = f;
    }
    if (st != NULL) {
        for (v = out->nVoices; v < PL_MAX_VOICES; ++v) {
            st->smoothTargetMidi[v] = -1.0f;
            st->smoothIntervalValid[v] = 0u;
        }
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
            /* WP-117: Pitch-Slope in stimmlosen Frames vergessen, damit der
             * naechste Ansatz nicht mit dem alten Gefaelle startet. */
            st->hasPrevInput = 0;
            st->slopeCtMs = 0.0f;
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
                st->onsetAgeMs = 0.0f;
            }
            /* Audit D5: unvoiced setzt den Choir-Anker-Kandidaten zurueck
             * (sonst bleibt choirCandNote ueber Konsonanten/Pausen stehen). */
            (void)choir_anchor_update(st, 0.0f, dtMs, 0, 0);
            return;
        }

        /* Frischer Zustand: Es gibt noch keine klingende Harmonie. Ein
         * definiertes leeres Ergebnis liefern, statt *out unberuehrt zu
         * lassen; der Aufrufer darf *out ohne Vorbelegung uebergeben. */
        if (!st->initialized) {
            memset(out, 0, sizeof(*out));
            out->activeMask = cfg->gridMask;
        }

        /* WP-100c: Portamento-Semantik wie bei gelassenen MIDI-Tasten.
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

        /* WP-117: Direkte Skalen-Voronoi-Zonen gelten nur im Scale-Modus
         * (nicht MIDI Chord). */
        {
            const int useScaleVoronoi = (cfg->isChordGrid == 0
                                         && cfg->gridMask != 0) ? 1 : 0;

            /* WP-117 S2: Pitch-Slope df0/dt (Cent/ms) fuer voiced Frames. */
            if (!st->initialized || st->onsetPending) {
                st->onsetAgeMs += dtMs;
                if (st->onsetAgeMs > 1000.0f)
                    st->onsetAgeMs = 1000.0f;
            }
            if (st->hasPrevInput && dtMs > 0.0f && dtMs < 50.0f) {
                float instSlope = (inputMidiF - st->prevInputMidi) * 100.0f
                                  / dtMs;
                const float a = 1.0f - expf(-dtMs / PL_HSLOPE_TAU_MS);
                instSlope = clamp_f(instSlope, -PL_HSLOPE_CLAMP_CT_MS,
                                    PL_HSLOPE_CLAMP_CT_MS);
                st->slopeCtMs += a * (instSlope - st->slopeCtMs);
            } else {
                st->slopeCtMs = 0.0f;
            }
            st->prevInputMidi = inputMidiF;
            st->hasPrevInput = 1;

        if (is_choir_voicing(cfg->voicing)) {
            /* WP-102: Choir-Voicings nutzen den vibrato-/schiefgesang-festen
             * Lead-Anker statt der schnellen 24/28-ms-Entprellung. */
            const int anchorCommit = choir_anchor_update(st, inputMidiF,
                                                         dtMs, 1,
                                                         useScaleVoronoi
                                                             ? cfg->gridMask
                                                             : 0);
            if (!wasInitialized && st->choirAnchorInit)
                st->initialized = 1;
            locked = (st->choirAnchorNote >= 0) ? st->choirAnchorNote
                   : ((st->lockedMidi >= 0) ? st->lockedMidi : 60);
            commit = anchorCommit;
            /* Ein bereits stabiler Anker (ohne offenen Silben-Onset) ist
             * sofort freigegeben, damit ein neuer/wiederholter Akkord nach
             * Chord-Hold-Off-Pause auch auf demselben Gesangston sofort
             * loest (out->nVoices == 0). */
            if (st->choirAnchorInit && !st->onsetPending) {
                commit = 1;
            } else if (st->onsetPending) {
                int onsetClear = 0;
                if (useScaleVoronoi) {
                    const int nearSc = nearest_scale_note(inputMidiF,
                                                          cfg->gridMask);
                    const int onsetWait = scale_onset_slope_wait(st, nearSc,
                                                                 inputMidiF,
                                                                 dtMs);
                    onsetClear = (nearSc == locked && !onsetWait) ? 1 : 0;
                } else if (fabsf(inputMidiF - (float)locked)
                           <= PL_HDEB_SEMIS) {
                    onsetClear = 1;
                }
                if (anchorCommit || onsetClear) {
                    st->onsetPending = 0;
                    commit = 1;
                }
            }
            st->lockedMidi = locked;
        } else {
            if (useScaleVoronoi) {
                /* WP-117 S1/S2: direkte Skalen-Voronoi-Quantisierung mit
                 * gap-proportionaler Schmitt-Hysterese und Pitch-Slope-Gate. */
                if (st->initialized && st->lockedMidi >= 0
                    && !(cfg->gridMask & PL_HB(wrap_pc(st->lockedMidi)))) {
                    /* Live-Tonart-/Skalenwechsel: alte Rastung gehoert
                     * nicht mehr zur Skala -> sauber neu einrasten. */
                    st->lockedMidi = nearest_scale_note(
                        (float)st->lockedMidi, cfg->gridMask);
                }
                if (!st->initialized || st->onsetPending) {
                    const int nearSc = nearest_scale_note(inputMidiF,
                                                          cfg->gridMask);
                    const int onsetWait = scale_onset_slope_wait(
                        st, nearSc, inputMidiF, dtMs);
                    const int hardCap = (dtMs < PL_HDEB_ONSET_MS
                        && st->onsetAgeMs >= PL_HONSET_MAX_WAIT_MS) ? 1 : 0;
                    if (st->initialized && nearSc == st->lockedMidi) {
                        if (!onsetWait || hardCap) {
                            st->onsetPending = 0;
                            st->candMidi = -1;
                            st->candHoldMs = 0.0f;
                            commit = 1;
                        }
                    } else {
                        if (nearSc == st->candMidi) {
                            if (!onsetWait)
                                st->candHoldMs += dtMs;
                        } else {
                            st->candMidi = nearSc;
                            st->candHoldMs = onsetWait ? 0.0f : dtMs;
                        }
                        if ((!onsetWait
                             && st->candHoldMs >= PL_HDEB_ONSET_MS)
                            || dtMs >= PL_HDEB_ONSET_MS || hardCap) {
                            const int lock = (hardCap
                                && st->candMidi >= 0) ? st->candMidi
                                                      : nearSc;
                            st->lockedMidi = lock;
                            st->initialized = 1;
                            st->onsetPending = 0;
                            st->candMidi = -1;
                            st->candHoldMs = 0.0f;
                            commit = 1;
                        }
                    }
                } else {
                    const int upN = scale_neighbor(st->lockedMidi,
                                                   cfg->gridMask, +1);
                    const int dnN = scale_neighbor(st->lockedMidi,
                                                   cfg->gridMask, -1);
                    const float upGap = (float)((upN > st->lockedMidi)
                                                ? (upN - st->lockedMidi) : 1);
                    const float dnGap = (float)((st->lockedMidi > dnN)
                                                ? (st->lockedMidi - dnN) : 1);
                    const float upThresh = (float)st->lockedMidi
                        + PL_HSCALE_HYST_FRAC * upGap;
                    const float dnThresh = (float)st->lockedMidi
                        - PL_HSCALE_HYST_FRAC * dnGap;
                    if (inputMidiF <= upThresh && inputMidiF >= dnThresh) {
                        st->candMidi = -1;
                        st->candHoldMs = 0.0f;
                        commit = 1;
                    } else {
                        int candSc = nearest_scale_note(inputMidiF,
                                                        cfg->gridMask);
                        if (candSc == st->lockedMidi) {
                            candSc = (inputMidiF > (float)st->lockedMidi)
                                ? upN : dnN;
                        }
                        if (scale_slope_veto(st, st->lockedMidi, candSc,
                                             dtMs)) {
                            st->candMidi = candSc;
                            st->candHoldMs = 0.0f;
                        } else {
                            if (candSc == st->candMidi) {
                                st->candHoldMs += dtMs;
                            } else {
                                st->candMidi = candSc;
                                st->candHoldMs = dtMs;
                            }
                            if (st->candHoldMs >= PL_HDEB_STEP_MS
                                || dtMs >= PL_HDEB_STEP_MS) {
                                st->lockedMidi = st->candMidi;
                                st->candMidi = -1;
                                st->candHoldMs = 0.0f;
                                commit = 1;
                            }
                        }
                    }
                }
            } else if (!st->initialized) {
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
                if (fabsf(inputMidiF - (float)st->lockedMidi)
                    <= PL_HDEB_SEMIS) {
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
            } else if (fabsf(inputMidiF - (float)st->lockedMidi)
                       <= PL_HDEB_SEMIS) {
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
            locked = st->lockedMidi;
        }
        }

        /* WP-81e: Nur die ZIELNOTEN warten auf den Commit. Solange eine
         * Harmonie klingt, laufen die Faktoren trotzdem in jedem Block gegen
         * die LIVE-Eingangshoehe weiter (kein Zacken waehrend der 28 ms). */
        if (!commit && !(st->initialized && out->nVoices > 0))
            return;
        /* Jede neue Note und jede frische Silbe startet 100 % konsonant. */
        if (!wasInitialized || wasOnset || locked != oldLocked)
            st->slowDrift = 0.0f;

        if (is_choir_voicing(cfg->voicing)) {
            /* WP-102: der DP loest nur bei echter Aenderung neu; sonst
             * laufen ausschliesslich die Live-Faktoren weiter (~0 CPU). */
            const int chordChanged = (!st->dpHasSolved
                || st->dpLastMask != cfg->gridMask
                || st->dpLastRootPc != cfg->rootPc
                || st->dpLastBassPc != cfg->bassPc
                || st->dpLastExplicitBass != cfg->explicitBass);
            const int settingsChanged = (!st->dpHasSolved
                || st->dpLastVoicing != (int)cfg->voicing
                || memcmp(st->dpLastCustomSlots, cfg->customSlots,
                          PL_HARMONY_MAX_CUSTOM_SLOTS) != 0
                || st->dpLastAvoidLead != cfg->avoidLead
                || st->dpLastMaxVoices != cfg->maxVoices
                || fabsf(cfg->motionPct - st->dpLastMotionPct) > 0.5f);
            const int anchorChanged = st->dpHasSolved
                && (st->choirPrevAnchorUsed != locked);
            const int dpNeeded = chordChanged || settingsChanged
                || (anchorChanged
                    && (cfg->isChordGrid == 0 || cfg->motionPct > 0.5f
                        || cfg->avoidLead != 0))
                || out->nVoices == 0;

            if (dpNeeded) {
                memset(out, 0, sizeof(*out));
                out->activeMask = cfg->gridMask;
                resolve_targets(st, inputMidiF, locked, cfg, dtMs, voiced,
                                out);
                compute_harmony_pans(out);
                st->dpHasSolved = 1;
                st->dpLastMask = cfg->gridMask;
                st->dpLastRootPc = cfg->rootPc;
                st->dpLastBassPc = cfg->bassPc;
                st->dpLastExplicitBass = cfg->explicitBass;
                st->dpLastVoicing = (int)cfg->voicing;
                memcpy(st->dpLastCustomSlots, cfg->customSlots,
                       PL_HARMONY_MAX_CUSTOM_SLOTS);
                st->dpLastAvoidLead = cfg->avoidLead;
                st->dpLastMotionPct = cfg->motionPct;
                st->dpLastMaxVoices = cfg->maxVoices;
                st->prevGridMask = cfg->gridMask;
                st->prevBassPc = cfg->bassPc;
                st->snapAfterPause = 0;
            }
        } else {
            /* Akkord-/Gitterwechsel und jede bestaetigte Noten- bzw.
             * Silbenaenderung setzen die Voicing-Ziele sofort um; die
             * Faktoren laufen in jedem Block live gegen die Eingangshoehe. */
            const int gridChanged = wasInitialized
                && (st->prevGridMask != cfg->gridMask
                    || st->prevBassPc != cfg->bassPc);
            int revoice = commit;

            if (gridChanged)
                revoice = 1;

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
        const int wasOnsetCommit = (wasOnset && commit) ? 1 : 0;
        apply_live_factors(st, inputMidiF, locked, cfg, dtMs, snapNow,
                           freezeDev, wasOnsetCommit, out);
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
