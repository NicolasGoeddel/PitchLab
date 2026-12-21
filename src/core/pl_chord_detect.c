/*
 * PitchLab - Live-MIDI-Akkorderkennung (Paket WP-81b), reines C11.
 *
 * Siehe pl_chord_detect.h fuer den Vertrag. Keine Allokation, kein Lock,
 * kein Log im Audio-Pfad.
 */
#include "pl_chord_detect.h"

#include <string.h>

#define PL_CB(k) ((uint16_t)(1u << (k)))
/* WP-102: grosszuegige, vom Nutzer freigegebene Entprellzeiten. */
#define PL_CHORD_SETTLE_MS          28.0  /* Ruhe nach dem letzten Event */
#define PL_CHORD_MAX_WAIT_MS        45.0  /* harte Obergrenze ab Burst-Start */
#define PL_CHORD_RELEASE_HOLD_MS    40.0  /* Staccato-Bruecke bei Hold = Off */
#define PL_OVERLAP_FRESH_WINDOW_MS  65.0  /* Frisch-Fenster relativ zu tNewest */
#define PL_OVERLAP_CONFIRM_MS      150.0  /* Recheck fuer bewusst gehaltene Altnoten */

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

/* WP-102: Abstand zweier Pitch-Classes in Halbtoenen (0..6). */
static int pc_dist(int a, int b)
{
    int d = wrap_pc(a) - wrap_pc(b);
    if (d < 0) d = -d;
    if (d > 6) d = 12 - d;
    return d;
}

/* WP-102: Startet/verlaengert das Settling-Fenster. */
static void begin_settling(PL_ChordDetect* cd)
{
    if (cd->state != PL_CHORD_STATE_SETTLING)
        cd->burstStartMs = cd->nowMs;
    cd->state = PL_CHORD_STATE_SETTLING;
    cd->settleDeadlineMs = cd->nowMs + PL_CHORD_SETTLE_MS;
    if (cd->settleDeadlineMs > cd->burstStartMs + PL_CHORD_MAX_WAIT_MS)
        cd->settleDeadlineMs = cd->burstStartMs + PL_CHORD_MAX_WAIT_MS;
    cd->releaseDeadlineMs = -1.0;
    cd->pending = 1;
}

static void clear_committed(PL_ChordDetect* cd)
{
    cd->committed.valid = 0;
    cd->committed.held = 0;
    cd->committed.pcMask = 0;
    cd->committed.rootPc = -1;
    cd->committed.bassPc = -1;
    cd->committed.quality = PL_CHORD_NONE;
    cd->committed.explicitBass = 0;
}

/*
 * WP-102: Ermittelt aus den aktiven Tasten den (ggf. gefilterten) Akkord und
 * committed ihn. `runOverlapFilter` unterdrueckt Ueberlapp-Altnoten des
 * vorigen Akkords, damit ein gestaffelter Wechsel nicht als Mischcluster
 * kleben bleibt.
 */
static void commit_chord(PL_ChordDetect* cd, int runOverlapFilter)
{
    uint8_t fresh[128];
    uint16_t mask = 0;
    int lowest = -1, secondLowest = -1;
    int n, freshCount = 0, oldCount = 0, anySuppressed = 0;
    int root = -1;
    int bassPc;
    PL_ChordQuality q = PL_CHORD_NONE;
    double tNewest = -1.0;

    for (n = 0; n < 128; ++n) {
        fresh[n] = 0;
        if ((cd->keyDown[n] || cd->sustained[n])
            && cd->pressMs[n] > tNewest)
            tNewest = cd->pressMs[n];
    }

    if (runOverlapFilter && tNewest >= 0.0) {
        int old[128];
        for (n = 0; n < 128; ++n) {
            old[n] = 0;
            if (!(cd->keyDown[n] || cd->sustained[n]))
                continue;
            if (tNewest - cd->pressMs[n] <= PL_OVERLAP_FRESH_WINDOW_MS) {
                fresh[n] = 1;
                ++freshCount;
            } else if (cd->inPrevCommitted[n]) {
                old[n] = 1;
                ++oldCount;
            }
        }
        if (oldCount > 0 && freshCount >= 3) {
            /* Fall A: klarer neuer Akkord (>= 3 frische Toene). */
            for (n = 0; n < 128; ++n)
                if (old[n]) { cd->suppressedOld[n] = 1; ++anySuppressed; }
        } else if (oldCount > 0 && freshCount == 2) {
            /* Fall B: nur die kleine Sekunde zur frischen Quinte/None
             * unterdruecken, gemeinsame Toene (Terz/None) bleiben. */
            for (n = 0; n < 128; ++n) {
                int f, collision = 0;
                if (!old[n])
                    continue;
                for (f = 0; f < 128; ++f)
                    if (fresh[f] && pc_dist(n, f) == 1)
                        collision = 1;
                if (collision) {
                    cd->suppressedOld[n] = 1;
                    ++anySuppressed;
                }
            }
        }
        cd->overlapRecheckMs = anySuppressed
            ? (tNewest + PL_OVERLAP_CONFIRM_MS) : -1.0;
    }

    for (n = 0; n < 128; ++n) {
        if (!(cd->keyDown[n] || cd->sustained[n]))
            continue;
        if (cd->suppressedOld[n])
            continue;
        mask |= PL_CB(wrap_pc(n));
        if (lowest < 0)
            lowest = n;
        else if (n > lowest && secondLowest < 0)
            secondLowest = n;
    }

    if (mask == 0) {
        /* Alle Toene unterdrueckt (Sonderfall): alten Akkord stehen lassen. */
        cd->state = PL_CHORD_STATE_COMMITTED;
        cd->pending = 0;
        return;
    }

    bassPc = wrap_pc(lowest);
    detect_quality(mask, bassPc, &root, &q);

    memset(cd->inPrevCommitted, 0, sizeof(cd->inPrevCommitted));
    for (n = 0; n < 128; ++n) {
        if (!(cd->keyDown[n] || cd->sustained[n]))
            continue;
        if (cd->suppressedOld[n])
            continue;
        cd->inPrevCommitted[n] = 1;
    }

    cd->committed.valid = 1;
    cd->committed.held = 0;
    cd->committed.rootPc = root;
    cd->committed.bassPc = bassPc;
    cd->committed.quality = q;
    cd->committed.pcMask = mask;
    cd->committed.explicitBass =
        (bassPc != root)
        || (secondLowest >= 0 && (secondLowest - lowest) >= 12);
    cd->state = PL_CHORD_STATE_COMMITTED;
    cd->pending = 0;
}

void pl_chord_detect_init(PL_ChordDetect* cd)
{
    if (cd == NULL)
        return;
    memset(cd, 0, sizeof(*cd));
    cd->committed.rootPc = -1;
    cd->committed.bassPc = -1;
    cd->committed.quality = PL_CHORD_NONE;
    cd->state = PL_CHORD_STATE_IDLE;
    cd->burstStartMs = -1.0;
    cd->settleDeadlineMs = -1.0;
    cd->releaseDeadlineMs = -1.0;
    cd->overlapRecheckMs = -1.0;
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
    memset(cd->inPrevCommitted, 0, sizeof(cd->inPrevCommitted));
    memset(cd->suppressedOld, 0, sizeof(cd->suppressedOld));
    memset(cd->pressMs, 0, sizeof(cd->pressMs));
    cd->sustainPedal = 0;
    cd->pending = 0;
    cd->collectMs = 0.0f;
    cd->sinceLastNoteMs = 0.0f;
    cd->dirtyRelease = 0;
    cd->overlapRecheckMs = -1.0;
    cd->releaseDeadlineMs = -1.0;
    cd->settleDeadlineMs = -1.0;
    cd->state = PL_CHORD_STATE_COMMITTED;
    cd->committed = saved;
    cd->committed.held = 1;
}

void pl_chord_detect_note_on(PL_ChordDetect* cd, int note)
{
    if (cd == NULL || note < 0 || note > 127)
        return;
    cd->keyDown[note] = 1;
    cd->sustained[note] = 0;
    cd->suppressedOld[note] = 0;
    cd->pressMs[note] = cd->nowMs;
    cd->dirtyRelease = 0;
    begin_settling(cd);
}

void pl_chord_detect_note_off(PL_ChordDetect* cd, int note)
{
    if (cd == NULL || note < 0 || note > 127)
        return;
    cd->keyDown[note] = 0;
    if (cd->sustainPedal) {
        cd->sustained[note] = 1;
        return;
    }
    cd->sustained[note] = 0;
    /* Zero-Jitter: ein bereits unterdrueckter Ueberlapp-Ton loest keine neue
     * Sammelphase aus. */
    if (cd->suppressedOld[note]) {
        cd->suppressedOld[note] = 0;
        return;
    }
    cd->dirtyRelease = 1;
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
        cd->dirtyRelease = 1;
    }
}

void pl_chord_detect_tick(PL_ChordDetect* cd, float dtMs, int holdEnabled,
                          PL_ChordInfo* out)
{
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

    /* 1) Anstehende Release-Auswertung mit dem LIVE-holdEnabled. */
    if (cd->dirtyRelease) {
        int n, count = 0, anyNew = 0;
        uint16_t mask = 0;
        cd->dirtyRelease = 0;
        for (n = 0; n < 128; ++n) {
            if (!(cd->keyDown[n] || cd->sustained[n]))
                continue;
            if (cd->suppressedOld[n])
                continue;
            ++count;
            mask |= PL_CB(wrap_pc(n));
            if (!cd->inPrevCommitted[n])
                anyNew = 1;
        }
        if (count == 0) {
            if (holdEnabled && cd->committed.valid) {
                cd->state = PL_CHORD_STATE_COMMITTED;
                cd->committed.held = 1;
                cd->pending = 0;
                cd->overlapRecheckMs = -1.0;
            } else if (cd->committed.valid) {
                cd->state = PL_CHORD_STATE_RELEASE_HOLD;
                cd->releaseDeadlineMs = cd->nowMs + PL_CHORD_RELEASE_HOLD_MS;
                cd->pending = 0;
                cd->overlapRecheckMs = -1.0;
            } else {
                cd->state = PL_CHORD_STATE_IDLE;
                cd->pending = 0;
            }
        } else {
            /* Pure-Finger-Lift-Schutz: waehrend eines Wechsels nur Finger
             * heben (keine neue Note) bricht den stehenden Akkord nicht ab.
             * Ein bewusstes Herabheben auf einen gueltigen Dreiklang
             * (pc_count >= 3) sammelt dagegen weiter. */
            if (!(holdEnabled && cd->committed.valid && !anyNew
                  && pc_count(mask) < 3))
                begin_settling(cd);
        }
    }

    /* Audit D1 / OPEN_TOPICS #3: Chord Hold On -> Off mit keiner gedrueckten
     * bzw. per Sustain gehaltenen Taste beendet den gehaltenen Akkord sofort
     * (klickfreie ~20-ms-Freigabe im Aufrufer). Sind noch Tasten aktiv, wird
     * nur das Hold-Flag geloescht. */
    if (!holdEnabled && cd->state == PL_CHORD_STATE_COMMITTED
        && cd->committed.valid && cd->committed.held) {
        int n, stillDown = 0;
        for (n = 0; n < 128; ++n) {
            if ((cd->keyDown[n] || cd->sustained[n])
                && !cd->suppressedOld[n]) {
                stillDown = 1;
                break;
            }
        }
        if (!stillDown) {
            clear_committed(cd);
            cd->state = PL_CHORD_STATE_IDLE;
            cd->pending = 0;
            cd->overlapRecheckMs = -1.0;
            cd->releaseDeadlineMs = -1.0;
        } else {
            cd->committed.held = 0;
        }
    }

    cd->nowMs += (double)dtMs;

    /* 2) Settling-Fenster abgelaufen -> commit mit Overlap-Filter. */
    if (cd->state == PL_CHORD_STATE_SETTLING
        && cd->nowMs >= cd->settleDeadlineMs - 1e-6)
        commit_chord(cd, 1);

    /* 3) Spaeteren Overlap-Recheck ausfuehren (bewusst gehaltene Altnoten). */
    if (cd->overlapRecheckMs >= 0.0
        && cd->nowMs >= cd->overlapRecheckMs - 1e-6) {
        int n, any = 0;
        cd->overlapRecheckMs = -1.0;
        for (n = 0; n < 128; ++n) {
            if (cd->suppressedOld[n] && (cd->keyDown[n] || cd->sustained[n])) {
                cd->suppressedOld[n] = 0;
                any = 1;
            }
        }
        if (any)
            commit_chord(cd, 0);
    }

    /* 4) Release-Hold aufloesen. */
    if (cd->state == PL_CHORD_STATE_RELEASE_HOLD) {
        if (holdEnabled && cd->committed.valid) {
            cd->state = PL_CHORD_STATE_COMMITTED;
            cd->committed.held = 1;
            cd->releaseDeadlineMs = -1.0;
        } else if (cd->nowMs >= cd->releaseDeadlineMs - 1e-6) {
            clear_committed(cd);
            cd->state = PL_CHORD_STATE_IDLE;
        }
    }

    cd->pending = (cd->state == PL_CHORD_STATE_SETTLING) ? 1 : 0;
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
