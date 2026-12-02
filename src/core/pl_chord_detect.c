/*
 * PitchLab - Live-MIDI-Akkorderkennung (Paket WP-81b), reines C11.
 *
 * Siehe pl_chord_detect.h fuer den Vertrag. Keine Allokation, kein Lock,
 * kein Log im Audio-Pfad.
 */
#include "pl_chord_detect.h"

#include <string.h>

#define PL_CB(k) ((uint16_t)(1u << (k)))
#define PL_COLLECT_WINDOW_MS 20.0f
#define PL_STAGGER_SETTLE_MS 10.0f
/* WP-82b: waehrend eines Akkordwechsels darf ein 1- oder 2-Noten-Fragment
 * den bereits stehenden Akkord erst nach dieser laengeren Frist ersetzen. */
#define PL_PARTIAL_TRANSITION_MS 45.0f

typedef struct {
    PL_ChordQuality quality;
    uint16_t        intervals;   /* relativ zum Grundton, C = 0 */
} PL_ChordTemplate;

/* Reihenfolge = Tie-Breaker: fruehere, gebraeuchlichere Qualitaeten gewinnen
 * bei gleicher Passgenauigkeit. */
static const PL_ChordTemplate kTemplates[] = {
    { PL_CHORD_5,       PL_CB(0) | PL_CB(7) },
    { PL_CHORD_MAJ,     PL_CB(0) | PL_CB(4) | PL_CB(7) },
    { PL_CHORD_MIN,     PL_CB(0) | PL_CB(3) | PL_CB(7) },
    { PL_CHORD_SUS2,    PL_CB(0) | PL_CB(2) | PL_CB(7) },
    { PL_CHORD_SUS4,    PL_CB(0) | PL_CB(5) | PL_CB(7) },
    { PL_CHORD_DIM,     PL_CB(0) | PL_CB(3) | PL_CB(6) },
    { PL_CHORD_AUG,     PL_CB(0) | PL_CB(4) | PL_CB(8) },
    { PL_CHORD_6,       PL_CB(0) | PL_CB(4) | PL_CB(7) | PL_CB(9) },
    { PL_CHORD_MIN6,    PL_CB(0) | PL_CB(3) | PL_CB(7) | PL_CB(9) },
    { PL_CHORD_MAJ7,    PL_CB(0) | PL_CB(4) | PL_CB(7) | PL_CB(11) },
    { PL_CHORD_DOM7,    PL_CB(0) | PL_CB(4) | PL_CB(7) | PL_CB(10) },
    { PL_CHORD_MIN7,    PL_CB(0) | PL_CB(3) | PL_CB(7) | PL_CB(10) },
    { PL_CHORD_MINMAJ7, PL_CB(0) | PL_CB(3) | PL_CB(7) | PL_CB(11) },
    { PL_CHORD_MIN7B5,  PL_CB(0) | PL_CB(3) | PL_CB(6) | PL_CB(10) },
    { PL_CHORD_DIM7,    PL_CB(0) | PL_CB(3) | PL_CB(6) | PL_CB(9) },
    { PL_CHORD_7B5,     PL_CB(0) | PL_CB(4) | PL_CB(6) | PL_CB(10) },
    { PL_CHORD_7SHARP5, PL_CB(0) | PL_CB(4) | PL_CB(8) | PL_CB(10) },
    { PL_CHORD_7SUS4,   PL_CB(0) | PL_CB(5) | PL_CB(7) | PL_CB(10) },
    { PL_CHORD_ADD9,    PL_CB(0) | PL_CB(2) | PL_CB(4) | PL_CB(7) },
    { PL_CHORD_MINADD9, PL_CB(0) | PL_CB(2) | PL_CB(3) | PL_CB(7) },
    { PL_CHORD_9,       PL_CB(0) | PL_CB(2) | PL_CB(4) | PL_CB(7) | PL_CB(10) },
    { PL_CHORD_MAJ9,    PL_CB(0) | PL_CB(2) | PL_CB(4) | PL_CB(7) | PL_CB(11) },
    { PL_CHORD_MIN9,    PL_CB(0) | PL_CB(2) | PL_CB(3) | PL_CB(7) | PL_CB(10) }
};

static const char* const kNoteNames[12] = {
    "C", "C#", "D", "Eb", "E", "F", "F#", "G", "G#", "A", "Bb", "B"
};

static const char* const kQualityNames[PL_CHORD_CUSTOM + 1] = {
    "", "", "5", "", "m", "sus2", "sus4", "dim", "aug", "6", "m6",
    "maj7", "7", "m7", "mMaj7", "m7b5", "dim7", "7b5", "7#5", "7sus4",
    "add9", "m(add9)", "9", "maj9", "m9", "?"
};

static int wrap_pc(int v)
{
    int p = v % 12;
    if (p < 0) p += 12;
    return p;
}

static int pc_count(uint16_t mask)
{
    int n = 0;
    while (mask != 0) {
        n += (mask & 1u) ? 1 : 0;
        mask = (uint16_t)(mask >> 1);
    }
    return n;
}

static uint16_t rotate_mask(uint16_t intervals, int root)
{
    uint16_t out = 0;
    int k;
    for (k = 0; k < 12; ++k)
        if (intervals & PL_CB(k))
            out |= PL_CB(wrap_pc(k + root));
    return out;
}

/* Wahlt aus einer aktiven pcMask Grundton und Qualitaet. Exakte Treffer
 * schlagen immer Teiltreffer; innerhalb einer Klasse gewinnt der Grundton
 * auf dem tiefsten gespielten Ton (Grundstellung), dann die einfachere
 * Qualitaet (Tabellenreihenfolge). Fehlt nur die Quinte, ist der Teiltreffer
 * erlaubt (z. B. rootless/no-5th C9). Sonst CUSTOM mit exaktem Gitter. */
static void detect_quality(uint16_t mask, int bassPc,
                           int* rootOut, PL_ChordQuality* qualityOut)
{
    const int nPc = pc_count(mask);
    int bestRoot = -1;
    int bestQuality = PL_CHORD_CUSTOM;
    int bestScore = -1;
    int r, t;

    *rootOut = (bassPc >= 0) ? bassPc : 0;
    *qualityOut = PL_CHORD_CUSTOM;

    if (nPc <= 1) {
        *qualityOut = (nPc == 1) ? PL_CHORD_NOTE : PL_CHORD_NONE;
        return;
    }

    for (r = 0; r < 12; ++r) {
        if ((mask & PL_CB(r)) == 0)
            continue;
        for (t = 0; t < (int)(sizeof(kTemplates) / sizeof(kTemplates[0])); ++t) {
            const uint16_t rotated = rotate_mask(kTemplates[t].intervals, r);
            const uint16_t extra   = (uint16_t)(rotated & ~mask);
            const uint16_t missing = (uint16_t)(mask & ~rotated);
            const uint16_t fifth   = PL_CB(wrap_pc(r + 7));
            int score;

            if (missing != 0)
                continue;                       /* gespielte Toene muessen passen */
            if (extra != 0 && extra != fifth)
                continue;                       /* nur die Quinte darf fehlen */

            score = (extra == 0) ? 100000 : 50000;
            if (r == bassPc)
                score += 10000;
            score += (PL_CHORD_CUSTOM - (int)kTemplates[t].quality);

            if (score > bestScore) {
                bestScore = score;
                bestRoot = r;
                bestQuality = (int)kTemplates[t].quality;
            }
        }
    }

    if (bestRoot >= 0) {
        *rootOut = bestRoot;
        *qualityOut = (PL_ChordQuality)bestQuality;
    } else {
        *rootOut = (bassPc >= 0) ? bassPc : 0;
        *qualityOut = PL_CHORD_CUSTOM;
    }
}

static int active_count(const PL_ChordDetect* cd, uint16_t* maskOut,
                        int* lowestOut)
{
    int n, count = 0;
    uint16_t mask = 0;
    int lowest = -1;

    for (n = 0; n < 128; ++n) {
        if (cd->keyDown[n] || cd->sustained[n]) {
            ++count;
            mask |= PL_CB(wrap_pc(n));
            if (lowest < 0)
                lowest = n;
        }
    }
    if (maskOut != NULL) *maskOut = mask;
    if (lowestOut != NULL) *lowestOut = lowest;
    return count;
}

void pl_chord_detect_init(PL_ChordDetect* cd)
{
    if (cd == NULL)
        return;
    memset(cd, 0, sizeof(*cd));
    cd->committed.rootPc = -1;
    cd->committed.bassPc = -1;
    cd->committed.quality = PL_CHORD_NONE;
}

void pl_chord_detect_reset(PL_ChordDetect* cd)
{
    pl_chord_detect_init(cd);
}

void pl_chord_detect_reset_keep_held(PL_ChordDetect* cd, int holdEnabled)
{
    PL_ChordInfo saved;

    if (cd == NULL)
        return;
    if (!holdEnabled || !cd->committed.valid || cd->committed.pcMask == 0) {
        pl_chord_detect_reset(cd);
        return;
    }

    saved = cd->committed;
    memset(cd->keyDown, 0, sizeof(cd->keyDown));
    memset(cd->sustained, 0, sizeof(cd->sustained));
    cd->sustainPedal = 0;
    cd->pending = 0;
    cd->collectMs = 0.0f;
    cd->sinceLastNoteMs = 0.0f;
    cd->committed = saved;
    cd->committed.held = 1;
}

void pl_chord_detect_note_on(PL_ChordDetect* cd, int note)
{
    if (cd == NULL || note < 0 || note > 127)
        return;
    if (!cd->pending) {
        /* Neues Sammelfenster ab der ersten Note des Akkords. */
        cd->collectMs = 0.0f;
        cd->pending = 1;
    }
    cd->keyDown[note] = 1;
    cd->sustained[note] = 0;
    cd->sinceLastNoteMs = 0.0f;
}

void pl_chord_detect_note_off(PL_ChordDetect* cd, int note)
{
    if (cd == NULL || note < 0 || note > 127)
        return;
    cd->keyDown[note] = 0;
    if (cd->sustainPedal)
        cd->sustained[note] = 1;
    else
        cd->sustained[note] = 0;
    /* WP-82b: Beim Wechsel die alte Taste erst loesen, dann den neuen Akkord
     * greifen. Solange gesammelt wird, wartet die Erkennung nach jedem
     * Note-Off erneut die Stagger-Settle-Zeit ab, statt einen Ueberlapp
     * aus altem und neuem Akkord zu committen. */
    if (cd->pending)
        cd->sinceLastNoteMs = 0.0f;
}

void pl_chord_detect_sustain(PL_ChordDetect* cd, int down)
{
    int n;
    if (cd == NULL)
        return;
    cd->sustainPedal = down ? 1 : 0;
    if (!cd->sustainPedal) {
        for (n = 0; n < 128; ++n)
            cd->sustained[n] = 0;
    }
}

void pl_chord_detect_tick(PL_ChordDetect* cd, float dtMs, int holdEnabled,
                          PL_ChordInfo* out)
{
    uint16_t mask = 0;
    int lowest = -1;
    int count;
    int bassPc = -1;

    if (out == NULL)
        return;
    if (cd == NULL) {
        memset(out, 0, sizeof(*out));
        out->rootPc = -1;
        out->bassPc = -1;
        out->quality = PL_CHORD_NONE;
        return;
    }

    if (!(dtMs > 0.0f) || dtMs > 1000.0f)
        dtMs = 0.0f;

    count = active_count(cd, &mask, &lowest);
    if (lowest >= 0)
        bassPc = wrap_pc(lowest);

    if (count > 0) {
        if (!cd->pending && cd->committed.valid
            && cd->committed.pcMask != mask) {
            /* WP-82b: Hebt der Spieler beim Akkordwechsel nur Finger
             * (`mask` ist echte Teilmenge des stehenden Akkords), bleibt der
             * committete Akkord stehen. Erst ein Note-On startet die neue
             * Sammlung; so entstehen keine 1-/2-Noten-Zwischenakkorde. */
            const int onlyLifting =
                (holdEnabled != 0)
                && ((mask & (uint16_t)(~cd->committed.pcMask)) == 0);
            if (!onlyLifting) {
                /* Teilweises Loslassen/Neu-Greifen ohne Note-On: neu sammeln,
                 * damit kein veralteter Akkord stehen bleibt. */
                cd->pending = 1;
                cd->collectMs = 0.0f;
                cd->sinceLastNoteMs = 0.0f;
            }
        }

        if (cd->pending) {
            const int partial = cd->committed.valid && pc_count(mask) < 3;
            const float windowMs = partial ? PL_PARTIAL_TRANSITION_MS
                                           : PL_COLLECT_WINDOW_MS;
            cd->collectMs += dtMs;
            cd->sinceLastNoteMs += dtMs;
            if (cd->collectMs >= windowMs
                || (pc_count(mask) >= 3
                    && cd->sinceLastNoteMs >= PL_STAGGER_SETTLE_MS)) {
                int root = -1;
                PL_ChordQuality q = PL_CHORD_NONE;
                detect_quality(mask, bassPc, &root, &q);
                cd->committed.valid = 1;
                cd->committed.held = 0;
                cd->committed.rootPc = root;
                cd->committed.bassPc = bassPc;
                cd->committed.quality = q;
                cd->committed.pcMask = mask;
                cd->pending = 0;
                cd->collectMs = 0.0f;
            }
        }
    } else {
        cd->pending = 0;
        cd->collectMs = 0.0f;
        cd->sinceLastNoteMs = 0.0f;
        if (holdEnabled && cd->committed.valid) {
            cd->committed.held = 1;
        } else {
            cd->committed.valid = 0;
            cd->committed.held = 0;
            cd->committed.pcMask = 0;
            cd->committed.rootPc = -1;
            cd->committed.bassPc = -1;
            cd->committed.quality = PL_CHORD_NONE;
        }
    }

    *out = cd->committed;
}

/* --- Formatierung (Message-/UI-Thread) ---------------------------------- */

static char* append_str(char* p, const char* end, const char* s)
{
    while (*s != '\0' && p < end)
        *p++ = *s++;
    return p;
}

void pl_chord_format_name(const PL_ChordInfo* info, char* out, int outCap)
{
    char* p;
    char* end;

    if (out == NULL || outCap <= 0)
        return;
    out[0] = '\0';
    if (info == NULL || !info->valid || info->rootPc < 0 || info->rootPc > 11)
        return;

    p = out;
    end = out + outCap - 1;
    p = append_str(p, end, kNoteNames[info->rootPc]);
    if (info->quality > PL_CHORD_NONE && info->quality <= PL_CHORD_CUSTOM)
        p = append_str(p, end, kQualityNames[info->quality]);
    if (info->bassPc >= 0 && info->bassPc != info->rootPc
        && info->quality != PL_CHORD_NOTE
        && info->quality != PL_CHORD_CUSTOM) {
        p = append_str(p, end, "/");
        p = append_str(p, end, kNoteNames[info->bassPc]);
    }
    *p = '\0';
}

void pl_chord_format_notes(uint16_t pcMask, int rootPc, char* out, int outCap)
{
    static const char kSep[] = { ' ', (char)0xE2, (char)0x80, (char)0xA2, ' ',
                                 '\0' };
    char* p;
    char* end;
    int first, k;

    if (out == NULL || outCap <= 0)
        return;
    out[0] = '\0';
    if (pcMask == 0 || rootPc < 0 || rootPc > 11)
        return;

    p = out;
    end = out + outCap - 1;
    first = 1;
    for (k = 0; k < 12; ++k) {
        const int pc = wrap_pc(rootPc + k);
        if ((pcMask & PL_CB(pc)) == 0)
            continue;
        if (!first)
            p = append_str(p, end, kSep);
        p = append_str(p, end, kNoteNames[pc]);
        first = 0;
    }
    *p = '\0';
}
