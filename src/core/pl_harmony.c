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

static const PL_HarmonyPart kVoiceParts[PL_HVOICE_COUNT][4] = {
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

static const uint8_t kVoiceCount[PL_HVOICE_COUNT] =
    { 1, 1, 1, 1, 2, 2, 3, 3, 4, 4 };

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

/* Entprellzeiten und Toleranzen (Werte bewusst als benannte Konstanten:
 * eine Aenderung wirkt hoerbar und ist eine Design-Entscheidung). */
#define PL_HDEB_ONSET_MS   24.0f  /* frische Silbe: kuerzere Bestaetigung */
#define PL_HDEB_STEP_MS    28.0f  /* Notenwechsel im Gesang */
#define PL_HPAUSE_MS       40.0f  /* ab hier gilt die Silbe als unterbrochen */
#define PL_HDEB_SEMIS       0.65f /* 30-Cent-Deadband/Hysterese */

void pl_harmony_init(PL_HarmonyState* st)
{
    if (st == NULL)
        return;
    st->lockedMidi = -1;
    st->initialized = 0;
    st->candMidi = -1;
    st->candHoldMs = 0.0f;
    st->unvoicedMs = 0.0f;
    st->onsetPending = 0;
}

void pl_harmony_reset(PL_HarmonyState* st)
{
    pl_harmony_init(st);
}

/* Kandidatenzone nachfuehren: Frames innerhalb von 0.65 Halbtoenen um die
 * Kandidatennote zaehlen als dieselbe Zone und sammeln Haltezeit. */
static void h_track_candidate(PL_HarmonyState* st, float inputMidiF, float dtMs)
{
    if (st->candMidi < 0
        || fabsf(inputMidiF - (float)st->candMidi) > PL_HDEB_SEMIS) {
        st->candMidi = (int)lroundf(inputMidiF);
        st->candHoldMs = dtMs;
    } else {
        st->candHoldMs += dtMs;
    }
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
    int vi, v, nv, locked, snapped;
    const int maxV = clamp_int(maxVoices, 0, PL_MAX_VOICES);
    int commit = 0;

    if (out == NULL)
        return;
    (void)rootPc;   /* fuer WP-81b bereits Teil der Schnittstelle */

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
            if (st->unvoicedMs >= PL_HPAUSE_MS) {
                st->onsetPending = 1;
                st->candMidi = -1;
                st->candHoldMs = 0.0f;
            }
            return;
        }

        st->unvoicedMs = 0.0f;
        if (!isfinite(inputMidiF)) {
            if (st->initialized)
                inputMidiF = (float)st->lockedMidi;
            else
                inputMidiF = 60.0f;
        }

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

        /* Noch nicht entschieden -> letzte Harmonie stehen lassen. */
        if (!commit)
            return;
        locked = st->lockedMidi;
    } else {
        locked = isfinite(inputMidiF) ? (int)lroundf(inputMidiF) : 60;
    }

    memset(out, 0, sizeof(*out));
    out->activeMask = gridMask;

    vi = clamp_int((int)voicing, 0, PL_HVOICE_COUNT - 1);
    nv = clamp_int((int)kVoiceCount[vi], 0, maxV);
    out->nVoices = nv;

    snapped = (gridMask != 0) ? snap_to_mask(locked, gridMask) : locked;

    for (v = 0; v < nv; ++v) {
        const PL_HarmonyPart* part = &kVoiceParts[vi][v];
        int target;

        if (part->kind == PL_HOCTAVE) {
            target = snapped + part->amount;
            if (bassPc >= 0 && part->role == PL_HROLE_BASS)
                target = snap_to_pc(target, bassPc);
        } else {
            target = step_degree(snapped, gridMask,
                                 (part->amount >= 0) ? 1 : -1,
                                 (part->amount >= 0) ? part->amount
                                                     : -part->amount);
        }

        target = clamp_int(target, 12, 108);
        out->targetMidi[v] = target;
        out->role[v] = part->role;

        {
            const float semis = (quantizedTrack != 0)
                ? ((float)target - inputMidiF)
                : ((float)target - (float)locked);
            float f = powf(2.0f, semis / 12.0f);
            if (!isfinite(f))
                f = 1.0f;
            if (f < 0.25f) f = 0.25f;
            if (f > 4.0f)  f = 4.0f;
            out->factor[v] = f;
        }
    }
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
    case PL_HROLE_NONE:
    default:                 return "-";
    }
}
