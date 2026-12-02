/*
 * PitchLab - Unit-Test fuer die Live-MIDI-Akkorderkennung (WP-81b).
 *
 * Reines C11. Prueft:
 *   C1  exakte Erkennung inkl. Cm, E7b5, m7b5, dim7, sus, add9, 9 und
 *       Slash-Akkorde (Umkehrungen),
 *   C2  das 20-ms-Sammelfenster bei gestaffelten Note-Ons,
 *   C3  Chord Hold an/aus sowie CC64-Sustain,
 *   C4  akkordbewusstes Voicing in pl_harmony (echte Akkordton-Schritte,
 *       Slash-Bass),
 *   C5  pl_chord_detect_reset_keep_held() bewahrt einen gehaltenen Akkord
 *       ueber einen Prepare-/Latenz-Neustart und loescht Live-Tasten.
 */
#include "pl_chord_detect.h"
#include "pl_harmony.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

static uint16_t mask_of(const int* notes, int n)
{
    uint16_t m = 0;
    int i;
    for (i = 0; i < n; ++i)
        m |= (uint16_t)(1u << (notes[i] % 12));
    return m;
}

static void feed_chord(PL_ChordDetect* cd, const int* notes, int n,
                       int hold, PL_ChordInfo* out)
{
    int i;
    for (i = 0; i < n; ++i)
        pl_chord_detect_note_on(cd, notes[i]);
    pl_chord_detect_tick(cd, 25.0f, hold, out);
}

static void expect_chord(const int* notes, int n, PL_ChordQuality q,
                         int root, int bass, const char* name)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;
    char sym[32];

    pl_chord_detect_init(&cd);
    feed_chord(&cd, notes, n, 1, &info);
    CHECK(info.valid == 1);
    CHECK(info.quality == q);
    CHECK(info.rootPc == root);
    CHECK(info.bassPc == bass);
    CHECK(info.pcMask == mask_of(notes, n));
    pl_chord_format_name(&info, sym, sizeof(sym));
    if (strcmp(sym, name) != 0)
        printf("  INFO: %s statt %s\n", sym, name);
    CHECK(strcmp(sym, name) == 0);
}

static void test_c1_recognition(void)
{
    static const int c[]      = { 60 };
    static const int cm[]     = { 60, 63, 67 };
    static const int c5[]     = { 60, 67 };
    static const int csus2[]  = { 60, 62, 67 };
    static const int csus4[]  = { 60, 65, 67 };
    static const int cdim[]   = { 60, 63, 66 };
    static const int caug[]   = { 60, 64, 68 };
    static const int c6[]     = { 60, 64, 67, 69 };
    static const int cm6[]    = { 60, 63, 67, 69 };
    static const int cmaj7[]  = { 60, 64, 67, 71 };
    static const int c7[]     = { 60, 64, 67, 70 };
    static const int cm7[]    = { 60, 63, 67, 70 };
    static const int cm7b5[]  = { 60, 63, 66, 70 };
    static const int cdim7[]  = { 60, 63, 66, 69 };
    static const int e7b5[]   = { 52, 56, 58, 62 };
    static const int cadd9[]  = { 60, 62, 64, 67 };
    static const int c9[]     = { 60, 62, 64, 67, 70 };
    static const int c_over_e[] = { 64, 72, 67 };
    static const int c_over_g[] = { 67, 72, 76 };

    printf("C1 - Akkorderkennung\n");
    expect_chord(c, 1, PL_CHORD_NOTE, 0, 0, "C");
    expect_chord(cm, 3, PL_CHORD_MIN, 0, 0, "Cm");
    expect_chord(c5, 2, PL_CHORD_5, 0, 0, "C5");
    expect_chord(csus2, 3, PL_CHORD_SUS2, 0, 0, "Csus2");
    expect_chord(csus4, 3, PL_CHORD_SUS4, 0, 0, "Csus4");
    expect_chord(cdim, 3, PL_CHORD_DIM, 0, 0, "Cdim");
    expect_chord(caug, 3, PL_CHORD_AUG, 0, 0, "Caug");
    expect_chord(c6, 4, PL_CHORD_6, 0, 0, "C6");
    expect_chord(cm6, 4, PL_CHORD_MIN6, 0, 0, "Cm6");
    expect_chord(cmaj7, 4, PL_CHORD_MAJ7, 0, 0, "Cmaj7");
    expect_chord(c7, 4, PL_CHORD_DOM7, 0, 0, "C7");
    expect_chord(cm7, 4, PL_CHORD_MIN7, 0, 0, "Cm7");
    expect_chord(cm7b5, 4, PL_CHORD_MIN7B5, 0, 0, "Cm7b5");
    expect_chord(cdim7, 4, PL_CHORD_DIM7, 0, 0, "Cdim7");
    expect_chord(e7b5, 4, PL_CHORD_7B5, 4, 4, "E7b5");
    expect_chord(cadd9, 4, PL_CHORD_ADD9, 0, 0, "Cadd9");
    expect_chord(c9, 5, PL_CHORD_9, 0, 0, "C9");
    expect_chord(c_over_e, 3, PL_CHORD_MAJ, 0, 4, "C/E");
    expect_chord(c_over_g, 3, PL_CHORD_MAJ, 0, 7, "C/G");
}

static void test_c2_collection_window(void)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;

    printf("C2 - 20-ms-Sammelfenster (gestaffelte Note-Ons)\n");
    pl_chord_detect_init(&cd);

    pl_chord_detect_note_on(&cd, 52);          /* E3 @ 0 ms */
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    CHECK(!info.valid);                        /* noch kein Einzelton-Commit */

    pl_chord_detect_tick(&cd, 2.0f, 1, &info); /* 7 ms */
    CHECK(!info.valid);

    pl_chord_detect_note_on(&cd, 56);          /* G#3 @ 7 ms */
    pl_chord_detect_tick(&cd, 1.0f, 1, &info);
    CHECK(!info.valid);

    pl_chord_detect_note_on(&cd, 58);          /* Bb3 @ 13 ms */
    pl_chord_detect_tick(&cd, 1.0f, 1, &info);
    CHECK(!info.valid);

    pl_chord_detect_note_on(&cd, 62);          /* D4 @ 18 ms */
    pl_chord_detect_tick(&cd, 1.0f, 1, &info);
    CHECK(!info.valid);                        /* 1 ms nach letzter Note: warten */

    pl_chord_detect_tick(&cd, 9.0f, 1, &info); /* 10 ms seit letzter Note */
    CHECK(info.valid);
    CHECK(info.quality == PL_CHORD_7B5);
    CHECK(info.rootPc == 4);
    CHECK(info.pcMask == mask_of((const int[]){52,56,58,62}, 4));
}

static void test_c3_hold_and_sustain(void)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;
    static const int cMajor[] = { 60, 64, 67 };
    static const int dMinor[] = { 62, 65, 69 };

    printf("C3 - Chord Hold + CC64-Sustain\n");

    /* Hold an: Akkord ueberlebt das Loslassen. */
    pl_chord_detect_init(&cd);
    feed_chord(&cd, cMajor, 3, 1, &info);
    CHECK(info.valid && !info.held);
    pl_chord_detect_note_off(&cd, 60);
    pl_chord_detect_note_off(&cd, 64);
    pl_chord_detect_note_off(&cd, 67);
    pl_chord_detect_tick(&cd, 25.0f, 1, &info);
    CHECK(info.valid && info.held);
    CHECK(info.rootPc == 0 && info.quality == PL_CHORD_MAJ);

    /* Naechster Akkord ersetzt den gehaltenen. */
    feed_chord(&cd, dMinor, 3, 1, &info);
    CHECK(info.valid && !info.held);
    CHECK(info.rootPc == 2 && info.quality == PL_CHORD_MIN);

    /* Hold aus: Loslassen loescht den Akkord. */
    pl_chord_detect_init(&cd);
    feed_chord(&cd, cMajor, 3, 0, &info);
    CHECK(info.valid);
    pl_chord_detect_note_off(&cd, 60);
    pl_chord_detect_note_off(&cd, 64);
    pl_chord_detect_note_off(&cd, 67);
    pl_chord_detect_tick(&cd, 25.0f, 0, &info);
    CHECK(!info.valid);

    /* Sustain haelt die Toene auch ohne Chord Hold. */
    pl_chord_detect_init(&cd);
    pl_chord_detect_sustain(&cd, 1);
    feed_chord(&cd, cMajor, 3, 0, &info);
    CHECK(info.valid);
    pl_chord_detect_note_off(&cd, 60);
    pl_chord_detect_note_off(&cd, 64);
    pl_chord_detect_note_off(&cd, 67);
    pl_chord_detect_tick(&cd, 25.0f, 0, &info);
    CHECK(info.valid && info.pcMask == mask_of(cMajor, 3));
    pl_chord_detect_sustain(&cd, 0);
    pl_chord_detect_tick(&cd, 25.0f, 0, &info);
    CHECK(!info.valid);
}

static void test_c4_chord_voicing(void)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    const uint16_t cMajor = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));

    printf("C4 - akkordbewusstes Voicing\n");

    /* E4 ueber C-Dur, Triad Close: C4 und G4 (nicht C5). */
    pl_harmony_init(&st);
    pl_harmony_resolve_chord_dt(&st, 64.0f, cMajor, 0, 0,
                                PL_HVOICE_TRIAD_CLOSE, 1, 4, 100.0f, 1, &r);
    CHECK(r.nVoices == 2);
    CHECK(r.targetMidi[0] == 60);
    CHECK(r.targetMidi[1] == 67);
    CHECK(r.role[0] == PL_HROLE_LOW_3RD);
    CHECK(r.role[1] == PL_HROLE_HIGH_3RD);

    /* Durchgangston D4: C4 und E4. */
    pl_harmony_init(&st);
    pl_harmony_resolve_chord_dt(&st, 62.0f, cMajor, 0, 0,
                                PL_HVOICE_TRIAD_CLOSE, 1, 4, 100.0f, 1, &r);
    CHECK(r.targetMidi[0] == 60);
    CHECK(r.targetMidi[1] == 64);

    /* Slash C/E, Triad + Bass: Bass auf E (5..17 st unter E4 = E3). */
    pl_harmony_init(&st);
    pl_harmony_resolve_chord_dt(&st, 64.0f, cMajor, 0, 4,
                                PL_HVOICE_TRIAD_BASS, 1, 4, 100.0f, 1, &r);
    CHECK(r.nVoices == 3);
    CHECK(r.role[0] == PL_HROLE_BASS);
    CHECK(r.targetMidi[0] % 12 == 4);
    CHECK(r.targetMidi[0] >= 64 - 17 && r.targetMidi[0] <= 64 - 5);
    CHECK(r.targetMidi[1] == 60);
    CHECK(r.targetMidi[2] == 67);

    /* Einzelne gehaltene Note blockiert nicht (Oktav-/Power-Rueckfall). */
    pl_harmony_init(&st);
    pl_harmony_resolve_chord_dt(&st, 60.0f, (uint16_t)(1u << 0), 0, 0,
                                PL_HVOICE_THIRD_AND_FIFTH, 1, 4, 100.0f, 1, &r);
    CHECK(r.nVoices == 2);
    CHECK(r.targetMidi[0] != 60 && r.targetMidi[1] != 60);
}

static void test_c5_reset_keep_held(void)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;
    static const int cMajor[] = { 60, 64, 67 };
    int n;
    int anyLive = 0;

    printf("C5 - reset_keep_held (Latenz-Neustart)\n");

    pl_chord_detect_init(&cd);
    feed_chord(&cd, cMajor, 3, 1, &info);
    CHECK(info.valid && !info.held);
    pl_chord_detect_note_off(&cd, 60);
    pl_chord_detect_note_off(&cd, 64);
    pl_chord_detect_note_off(&cd, 67);
    pl_chord_detect_tick(&cd, 25.0f, 1, &info);
    CHECK(info.valid && info.held);
    CHECK(info.quality == PL_CHORD_MAJ && info.rootPc == 0
          && info.bassPc == 0 && info.pcMask == mask_of(cMajor, 3));

    /* Put live physical / collection state back, then simulate the host
     * deactivate()/activate() (latency change) reset. */
    pl_chord_detect_note_on(&cd, 72);
    pl_chord_detect_sustain(&cd, 1);
    CHECK(cd.keyDown[72] && cd.sustainPedal && cd.pending);

    pl_chord_detect_reset_keep_held(&cd, 1);
    CHECK(cd.committed.valid && cd.committed.held == 1);
    CHECK(cd.committed.quality == PL_CHORD_MAJ && cd.committed.rootPc == 0
          && cd.committed.bassPc == 0
          && cd.committed.pcMask == mask_of(cMajor, 3));
    for (n = 0; n < 128; ++n)
        if (cd.keyDown[n] || cd.sustained[n])
            anyLive = 1;
    CHECK(!anyLive);
    CHECK(cd.sustainPedal == 0 && cd.pending == 0
          && cd.collectMs == 0.0f && cd.sinceLastNoteMs == 0.0f);

    /* The next tick with hold still reports the preserved chord. */
    pl_chord_detect_tick(&cd, 25.0f, 1, &info);
    CHECK(info.valid && info.held && info.quality == PL_CHORD_MAJ
          && info.rootPc == 0 && info.bassPc == 0
          && info.pcMask == mask_of(cMajor, 3));

    /* holdEnabled == 0 performs a full reset (Chord Hold = Off). */
    pl_chord_detect_reset_keep_held(&cd, 0);
    CHECK(!cd.committed.valid && cd.committed.pcMask == 0
          && cd.committed.rootPc == -1 && cd.committed.bassPc == -1
          && cd.committed.quality == PL_CHORD_NONE);

    /* NULL is a harmless no-op. */
    pl_chord_detect_reset_keep_held(NULL, 1);
}

/* WP-82b: Beim Wechsel C -> G/B darf weder ein C-only- noch ein C+B-Fragment
 * committet werden; der alte Akkord steht, bis G/B sauber anliegt. */
static void test_c6_transition_no_garbage(void)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;
    static const int cMajor[] = { 60, 64, 67 };
    static const int gOverB[] = { 35, 55, 62 };
    const uint16_t cMask = mask_of(cMajor, 3);
    const uint16_t gMask = mask_of(gOverB, 3);

    printf("C6 - Akkordwechsel C -> G/B ohne Zwischenmuell\n");

    pl_chord_detect_init(&cd);
    feed_chord(&cd, cMajor, 3, 1, &info);
    CHECK(info.valid && info.quality == PL_CHORD_MAJ && info.rootPc == 0
          && info.pcMask == cMask);

    /* E und G loslassen, C bleibt 30 ms liegen: kein C-only-Commit. */
    pl_chord_detect_note_off(&cd, 64);
    pl_chord_detect_note_off(&cd, 67);
    pl_chord_detect_tick(&cd, 30.0f, 1, &info);
    CHECK(info.valid && info.quality == PL_CHORD_MAJ && info.rootPc == 0
          && info.bassPc == 0 && info.pcMask == cMask);

    /* G/B gestaffelt ueber 15 ms landen, C dabei loslassen. */
    pl_chord_detect_note_on(&cd, 35);
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    CHECK(info.quality == PL_CHORD_MAJ && info.rootPc == 0
          && info.pcMask == cMask);

    pl_chord_detect_note_on(&cd, 55);
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    CHECK(info.quality == PL_CHORD_MAJ && info.rootPc == 0
          && info.pcMask == cMask);

    pl_chord_detect_note_on(&cd, 62);
    pl_chord_detect_note_off(&cd, 60);
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    CHECK(info.quality == PL_CHORD_MAJ && info.rootPc == 0
          && info.pcMask == cMask);

    /* Settle-Zeit nach dem letzten Note-Off: direkt G/B. */
    pl_chord_detect_tick(&cd, 10.0f, 1, &info);
    CHECK(info.valid && info.quality == PL_CHORD_MAJ);
    CHECK(info.rootPc == 7 && info.bassPc == 11);
    CHECK(info.pcMask == gMask);
}

int main(void)
{
    printf("chord_detect_test: Start\n");
    test_c1_recognition();
    test_c2_collection_window();
    test_c3_hold_and_sustain();
    test_c4_chord_voicing();
    test_c5_reset_keep_held();
    test_c6_transition_no_garbage();

    if (g_failures == 0) {
        printf("chord_detect_test: PASS\n");
        return 0;
    }
    printf("chord_detect_test: FAIL (%d)\n", g_failures);
    return 1;
}
