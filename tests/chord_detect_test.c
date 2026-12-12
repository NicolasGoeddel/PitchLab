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
    /* WP-102: 30 ms > PL_CHORD_SETTLE_MS (28 ms). */
    pl_chord_detect_tick(cd, 30.0f, hold, out);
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

    printf("C2 - WP-102: Settling 28 ms / Max-Wait 45 ms (Staffelung)\n");
    pl_chord_detect_init(&cd);

    pl_chord_detect_note_on(&cd, 52);          /* E3 @ 0 ms */
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    CHECK(!info.valid);                        /* noch kein Einzelton-Commit */

    pl_chord_detect_tick(&cd, 2.0f, 1, &info); /* 7 ms */
    CHECK(!info.valid);

    pl_chord_detect_note_on(&cd, 56);          /* G#3 @ 7 ms */
    pl_chord_detect_tick(&cd, 1.0f, 1, &info);
    CHECK(!info.valid);

    pl_chord_detect_note_on(&cd, 58);          /* Bb3 @ 8 ms */
    pl_chord_detect_tick(&cd, 1.0f, 1, &info);
    CHECK(!info.valid);

    pl_chord_detect_note_on(&cd, 62);          /* D4 @ 9 ms */
    pl_chord_detect_tick(&cd, 1.0f, 1, &info);
    CHECK(!info.valid);                        /* 1 ms nach letzter Note: warten */

    /* 25 ms spaeter (34 ms, vor Settle-Ende): weiter pending. */
    pl_chord_detect_tick(&cd, 25.0f, 1, &info);
    CHECK(!info.valid);

    /* Bei 45 ms (Max-Wait) steht E7b5 sauber. */
    pl_chord_detect_tick(&cd, 10.0f, 1, &info);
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

    /* Hold aus: 40-ms-Staccato-Bruecke haelt den Akkord, danach loescht er. */
    pl_chord_detect_init(&cd);
    feed_chord(&cd, cMajor, 3, 0, &info);
    CHECK(info.valid);
    pl_chord_detect_note_off(&cd, 60);
    pl_chord_detect_note_off(&cd, 64);
    pl_chord_detect_note_off(&cd, 67);
    pl_chord_detect_tick(&cd, 25.0f, 0, &info);
    CHECK(info.valid);                       /* noch in der Release-Hold-Bruecke */
    pl_chord_detect_tick(&cd, 45.0f, 0, &info);
    CHECK(!info.valid);                      /* nach 40 ms sauber geloescht */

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
    CHECK(info.valid);                       /* Release-Hold-Bruecke */
    pl_chord_detect_tick(&cd, 45.0f, 0, &info);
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

    /* Settle-Zeit (30 ms) nach dem letzten Note-Off: direkt G/B. */
    pl_chord_detect_tick(&cd, 30.0f, 1, &info);
    CHECK(info.valid && info.quality == PL_CHORD_MAJ);
    CHECK(info.rootPc == 7 && info.bassPc == 11);
    CHECK(info.pcMask == gMask);
}

/* WP-102 C7: schlampiger E -> F-Wechsel mit 25 ms Tastenueberlapp darf weder
 * auf dem Mischcluster kleben noch Zwischenakkorde committen. */
static void test_c7_sloppy_overlap(void)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;
    static const int eMaj[] = { 52, 56, 59 };   /* E3 G#3 B3 */
    static const int fMaj[] = { 53, 57, 60 };   /* F3 A3 C4 */
    uint16_t last;
    int changes = 0, i;

    printf("C7 - Sloppy E -> F Ueberlapp (25 ms)\n");

    pl_chord_detect_init(&cd);
    feed_chord(&cd, eMaj, 3, 1, &info);
    CHECK(info.valid && info.rootPc == 4 && info.quality == PL_CHORD_MAJ);
    pl_chord_detect_tick(&cd, 470.0f, 1, &info);  /* 500 ms gehalten */
    last = info.pcMask;

    /* F-A-C ueber 15 ms staffeln, waehrend E-G#-B noch liegen. */
    pl_chord_detect_note_on(&cd, 53);
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    pl_chord_detect_note_on(&cd, 57);
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    pl_chord_detect_note_on(&cd, 60);
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);

    /* Alte Tasten 25 ms spaeter loslassen. */
    pl_chord_detect_note_off(&cd, 52);
    pl_chord_detect_note_off(&cd, 56);
    pl_chord_detect_note_off(&cd, 59);
    pl_chord_detect_tick(&cd, 25.0f, 1, &info);

    for (i = 0; i < 40; ++i) {
        pl_chord_detect_tick(&cd, 5.0f, 1, &info);
        if (info.pcMask != last) {
            ++changes;
            last = info.pcMask;
            CHECK(info.rootPc == 5);
            CHECK(info.quality == PL_CHORD_MAJ);
        }
    }
    CHECK(changes == 1);              /* direkt F, kein E? / Fmaj7-Zwischenstand */
    CHECK(info.pcMask == mask_of(fMaj, 3));
}

/* WP-102 C8: gemeinsamer Ton C bleibt, klebendes E neben frischem F wird
 * sofort unterdrueckt -> direkter F/C-Wechsel ohne Fmaj7/C-Haenger. */
static void test_c8_common_tone(void)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;
    static const int cMaj[] = { 60, 64, 67 };   /* C4 E4 G4 */
    static const int fOverC[] = { 60, 65, 69 }; /* C4 F4 A4 */
    uint16_t last;
    int changes = 0, i;

    printf("C8 - Gemeinsamer Ton C, klebendes E (C -> F/C)\n");

    pl_chord_detect_init(&cd);
    feed_chord(&cd, cMaj, 3, 1, &info);
    CHECK(info.valid && info.rootPc == 0 && info.quality == PL_CHORD_MAJ);
    pl_chord_detect_tick(&cd, 470.0f, 1, &info);
    last = info.pcMask;

    /* G loslassen, F und A greifen, C und E bleiben liegen. */
    pl_chord_detect_note_off(&cd, 67);
    pl_chord_detect_note_on(&cd, 65);
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    pl_chord_detect_note_on(&cd, 69);

    /* E bleibt noch ~100 ms kleben (vor dem 150-ms-Recheck). */
    for (i = 0; i < 20; ++i) {
        pl_chord_detect_tick(&cd, 5.0f, 1, &info);
        if (info.pcMask != last) {
            ++changes;
            last = info.pcMask;
        }
    }
    CHECK(changes == 1);
    CHECK(info.valid);
    CHECK(info.rootPc == 5 && info.quality == PL_CHORD_MAJ);
    CHECK(info.bassPc == 0);
    CHECK(info.pcMask == mask_of(fOverC, 3));
}

/* WP-102 C9: bewusst gehaltenes E (vorher E-Dur-Bass) wird zunaechst
 * unterdrueckt und nach 150 ms sauber als Fmaj7/E nachgereicht. */
static void test_c9_intentional_maj7(void)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;
    static const int eMaj[] = { 52, 56, 59 };   /* E3 G#3 B3 */
    static const int fMaj[] = { 53, 57, 60 };   /* F3 A3 C4 */
    static const int fmaj7OverE[] = { 52, 53, 57, 60 };
    int i, sawF = 0, sawFmaj7 = 0;

    printf("C9 - Bewusst gehaltenes E (Fmaj7/E nach 150 ms)\n");

    pl_chord_detect_init(&cd);
    feed_chord(&cd, eMaj, 3, 1, &info);
    CHECK(info.valid && info.rootPc == 4);
    pl_chord_detect_tick(&cd, 470.0f, 1, &info);

    /* G#/B loslassen, F-A-C greifen, E bleibt absichtlich liegen. */
    pl_chord_detect_note_off(&cd, 56);
    pl_chord_detect_note_off(&cd, 59);
    pl_chord_detect_note_on(&cd, 53);
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    pl_chord_detect_note_on(&cd, 57);
    pl_chord_detect_tick(&cd, 5.0f, 1, &info);
    pl_chord_detect_note_on(&cd, 60);

    for (i = 0; i < 60; ++i) {
        pl_chord_detect_tick(&cd, 5.0f, 1, &info);
        if (info.valid && info.pcMask == mask_of(fMaj, 3))
            sawF = 1;
        if (info.valid && info.pcMask == mask_of(fmaj7OverE, 4)) {
            sawFmaj7 = 1;
            CHECK(info.rootPc == 5);
            CHECK(info.quality == PL_CHORD_MAJ7);
            CHECK(info.bassPc == 4);
            CHECK(info.explicitBass == 1);
        }
    }
    CHECK(sawF);
    CHECK(sawFmaj7);
}

/* WP-102 C10: 25-ms-Staccato-Luecke bei Hold = Off wird ueberbrueckt. */
static void test_c10_staccato_bridge(void)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;
    static const int cMaj[] = { 60, 64, 67 };
    static const int fMaj[] = { 53, 57, 60 };

    printf("C10 - Staccato-Bruecke (Chord Hold = Off)\n");

    pl_chord_detect_init(&cd);
    feed_chord(&cd, cMaj, 3, 0, &info);
    CHECK(info.valid && info.rootPc == 0);

    pl_chord_detect_note_off(&cd, 60);
    pl_chord_detect_note_off(&cd, 64);
    pl_chord_detect_note_off(&cd, 67);
    pl_chord_detect_tick(&cd, 25.0f, 0, &info);
    CHECK(info.valid);                 /* kein Drop auf IDLE */

    /* Noch innerhalb der Bruecke F-A-C greifen. */
    pl_chord_detect_note_on(&cd, 53);
    pl_chord_detect_note_on(&cd, 57);
    pl_chord_detect_note_on(&cd, 60);
    pl_chord_detect_tick(&cd, 30.0f, 0, &info);
    CHECK(info.valid && info.rootPc == 5 && info.quality == PL_CHORD_MAJ);
    CHECK(info.pcMask == mask_of(fMaj, 3));

    /* 45 ms mit 0 Tasten loeschen sauber. */
    pl_chord_detect_note_off(&cd, 53);
    pl_chord_detect_note_off(&cd, 57);
    pl_chord_detect_note_off(&cd, 60);
    pl_chord_detect_tick(&cd, 25.0f, 0, &info);
    CHECK(info.valid);
    pl_chord_detect_tick(&cd, 45.0f, 0, &info);
    CHECK(!info.valid);
}

/* WP-102 C11: expliziter Tieftbass vs. normaler Dreiklang vs. Slash. */
static void test_c11_explicit_bass(void)
{
    PL_ChordDetect cd;
    PL_ChordInfo info;
    static const int deepC[] = { 24, 36, 40, 43 };  /* C1 + C2-E2-G2 */
    static const int triad[] = { 48, 52, 55 };      /* C3-E3-G3 */
    static const int slashCe[] = { 64, 72, 67 };    /* E4-C5-G4 */
    char sym[16];

    printf("C11 - Expliziter Tieftbass (explicitBass)\n");

    pl_chord_detect_init(&cd);
    feed_chord(&cd, deepC, 4, 1, &info);
    CHECK(info.valid);
    CHECK(info.rootPc == 0 && info.bassPc == 0);
    CHECK(info.explicitBass == 1);
    pl_chord_format_name(&info, sym, sizeof(sym));
    CHECK(strcmp(sym, "C") == 0);

    pl_chord_detect_init(&cd);
    feed_chord(&cd, triad, 3, 1, &info);
    CHECK(info.valid && info.explicitBass == 0);

    pl_chord_detect_init(&cd);
    feed_chord(&cd, slashCe, 3, 1, &info);
    CHECK(info.valid && info.explicitBass == 1);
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
    test_c7_sloppy_overlap();
    test_c8_common_tone();
    test_c9_intentional_maj7();
    test_c10_staccato_bridge();
    test_c11_explicit_bass();

    if (g_failures == 0) {
        printf("chord_detect_test: PASS\n");
        return 0;
    }
    printf("chord_detect_test: FAIL (%d)\n", g_failures);
    return 1;
}
