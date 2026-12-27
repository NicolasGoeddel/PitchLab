/*
 * PitchLab - Unit-Test fuer das diatonische Harmonie-Modul (WP-81a).
 *
 * Reines C11. Prueft Skalenmasken ueber alle 12 Tonarten, diatonisches
 * Stepping/Voicing, 30-Cent-Hysterese, Follow-Vibrato vs. Quantized sowie
 * Randfaelle (chromatische Eingaben, C0/C8, NaN/Inf).
 */
#include "pl_harmony.h"
#include "pl_chord_detect.h"   /* WP-102: PL_ChordQuality */
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_rt_guard.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

static int close_enough(double a, double b, double eps)
{
    return fabs(a - b) <= eps;
}

static uint16_t mask_bits6(int a, int b, int c, int d, int e, int f)
{
    uint16_t m = 0;
    m |= (uint16_t)(1u << a);
    m |= (uint16_t)(1u << b);
    m |= (uint16_t)(1u << c);
    m |= (uint16_t)(1u << d);
    m |= (uint16_t)(1u << e);
    m |= (uint16_t)(1u << f);
    return m;
}

static uint16_t mask_bits(int a, int b, int c, int d, int e, int f, int g)
{
    return (uint16_t)(mask_bits6(a, b, c, d, e, f) | (uint16_t)(1u << g));
}

static void test_h1_scales(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    const uint16_t eHarmMin = mask_bits(0, 3, 4, 6, 7, 9, 11);
    const uint16_t gBlues = mask_bits6(0, 1, 2, 5, 7, 10);
    int key, s;

    printf("H1 - Skalenmasken\n");
    CHECK(pl_harmony_scale_mask(0, PL_HSCALE_MAJOR) == cMajor);
    CHECK(pl_harmony_scale_mask(9, PL_HSCALE_NATURAL_MINOR) == cMajor);
    CHECK(pl_harmony_scale_mask(4, PL_HSCALE_HARMONIC_MINOR) == eHarmMin);
    CHECK(pl_harmony_scale_mask(2, PL_HSCALE_DORIAN) == cMajor);
    CHECK(pl_harmony_scale_mask(7, PL_HSCALE_BLUES) == gBlues);

    /* Jede Tonart/jede Skala enthaelt den Grundton; nie eine leere Maske. */
    for (key = 0; key < 12; ++key) {
        for (s = 0; s < PL_HSCALE_COUNT; ++s) {
            const uint16_t m = pl_harmony_scale_mask(key, (PL_HarmonyScale)s);
            CHECK(m != 0);
            CHECK((m & (uint16_t)(1u << key)) != 0);
        }
    }
    /* Klemmverhalten. */
    CHECK(pl_harmony_scale_mask(-1, PL_HSCALE_MAJOR)
          == pl_harmony_scale_mask(11, PL_HSCALE_MAJOR));
    CHECK(pl_harmony_scale_mask(12, PL_HSCALE_MAJOR)
          == pl_harmony_scale_mask(0, PL_HSCALE_MAJOR));
    CHECK(pl_harmony_scale_mask(0, (PL_HarmonyScale)99)
          == pl_harmony_scale_mask(0, PL_HSCALE_MAJOR));
}

static void resolve_single(float midi, PL_HarmonyVoicing v, int maxVoices,
                           PL_HarmonyResult* out)
{
    PL_HarmonyState st;
    pl_harmony_init(&st);
    pl_harmony_resolve_grid(&st, midi, pl_harmony_scale_mask(0, PL_HSCALE_MAJOR),
                            0, -1, v, 0, maxVoices, out);
}

static void test_h2_stepping(void)
{
    PL_HarmonyResult r;

    printf("H2 - Diatonisches Stepping und Voicings\n");

    resolve_single(60.0f, PL_HVOICE_THIRD_ABOVE, 4, &r);
    CHECK(r.nVoices == 1);
    CHECK(r.targetMidi[0] == 64);
    CHECK(r.role[0] == PL_HROLE_HIGH_3RD);

    resolve_single(62.0f, PL_HVOICE_THIRD_ABOVE, 4, &r);
    CHECK(r.targetMidi[0] == 65);
    resolve_single(64.0f, PL_HVOICE_THIRD_ABOVE, 4, &r);
    CHECK(r.targetMidi[0] == 67);
    resolve_single(65.0f, PL_HVOICE_THIRD_ABOVE, 4, &r);
    CHECK(r.targetMidi[0] == 69);

    resolve_single(60.0f, PL_HVOICE_TRIAD_BASS, 8, &r);
    CHECK(r.nVoices == 3);
    CHECK(r.role[0] == PL_HROLE_BASS);
    CHECK(r.role[1] == PL_HROLE_LOW_3RD);
    CHECK(r.role[2] == PL_HROLE_HIGH_3RD);
    CHECK(r.targetMidi[0] == 48);   /* Oktavbass */
    CHECK(r.targetMidi[1] == 57);   /* A3: zwei Schritte unter C4 */
    CHECK(r.targetMidi[2] == 64);   /* E4: zwei Schritte ueber C4 */

    /* maxVoices begrenzt die festen Slots. */
    resolve_single(60.0f, PL_HVOICE_TRIAD_BASS, 2, &r);
    CHECK(r.nVoices == 2);
    CHECK(r.role[0] == PL_HROLE_BASS);
    CHECK(r.role[1] == PL_HROLE_LOW_3RD);
    resolve_single(60.0f, PL_HVOICE_FOUR_PART, 0, &r);
    CHECK(r.nVoices == 0);

    /* Rollen-Labels. */
    CHECK(pl_harmony_role_short(PL_HROLE_BASS) != NULL);
    CHECK(pl_harmony_role_short(PL_HROLE_LOW_3RD)[0] == '-');
    CHECK(pl_harmony_role_short(PL_HROLE_HIGH_5TH)[0] == '+');
}

static void test_h3_hysteresis(void)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    const uint16_t mask = pl_harmony_scale_mask(0, PL_HSCALE_MAJOR);
    const uint16_t cTriad = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));

    printf("H3 - Diatonische Voronoi-Hysterese (WP-117)\n");

    /* WP-117: Scale-Modus quantisiert direkt auf Skalenstufen. Abwaerts
     * C4 -> B3 (1-Halbton-Luecke): Schwelle 60 - 0.65 = 59.35. */
    pl_harmony_init(&st);
    pl_harmony_resolve_grid(&st, 60.0f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(st.initialized == 1);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_grid(&st, 59.75f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_grid(&st, 59.40f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_grid(&st, 59.30f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(st.lockedMidi == 59);

    /* Aufwaerts C4 -> D4 (2-Halbton-Luecke): Schwelle 60 + 0.65*2 = 61.30.
     * 60.66 und 61.20 liegen noch in C4s Zone, 61.35 schaltet direkt auf D4. */
    pl_harmony_init(&st);
    pl_harmony_resolve_grid(&st, 60.0f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_grid(&st, 60.25f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_grid(&st, 60.66f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_grid(&st, 61.20f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_grid(&st, 61.35f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(st.lockedMidi == 62);

    /* MIDI Chord bleibt chromatisch (+-0.65): 60.60 -> 60, 60.66 -> 61. */
    pl_harmony_init(&st);
    pl_harmony_resolve_chord_dt(&st, 60.0f, cTriad, 0, -1,
                                PL_HVOICE_THIRD_ABOVE, 0, 4, 100.0f, 1, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_chord_dt(&st, 60.60f, cTriad, 0, -1,
                                PL_HVOICE_THIRD_ABOVE, 0, 4, 100.0f, 1, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_chord_dt(&st, 60.66f, cTriad, 0, -1,
                                PL_HVOICE_THIRD_ABOVE, 0, 4, 100.0f, 1, &r);
    CHECK(st.lockedMidi == 61);
}

static void test_h4_tracking(void)
{
    PL_HarmonyState st;
    PL_HarmonyResult follow, quant;
    const uint16_t mask = pl_harmony_scale_mask(0, PL_HSCALE_MAJOR);
    const double wantFollow = pow(2.0, 4.0 / 12.0);
    const double wantQuant = pow(2.0, 3.8 / 12.0);

    printf("H4 - Follow Vibrato vs. Quantized\n");
    pl_harmony_init(&st);
    pl_harmony_resolve_grid(&st, 60.2f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &follow);
    CHECK(follow.targetMidi[0] == 64);
    CHECK(close_enough(follow.factor[0], wantFollow, 1e-5));
    /* follow -> E4 + 20 Cent (Vibrato bleibt). */

    pl_harmony_init(&st);
    pl_harmony_resolve_grid(&st, 60.2f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            1, 4, &quant);
    CHECK(quant.targetMidi[0] == 64);
    CHECK(close_enough(quant.factor[0], wantQuant, 1e-5));
    /* quantized -> exaktes E4. */
}

static void test_h5_edges(void)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    const uint16_t mask = pl_harmony_scale_mask(0, PL_HSCALE_MAJOR);
    int v, vi;

    printf("H5 - Randfaelle (chromatisch, C0/C8, NaN/Inf)\n");

    /* Chromatisch ausserhalb der Skala: Quantisierung faellt auf einen
     * erlaubten Nachbarn (hier aufwaerts bei Gleichstand). */
    pl_harmony_init(&st);
    pl_harmony_resolve_grid(&st, 61.0f, mask, 0, -1, PL_HVOICE_THIRD_ABOVE,
                            0, 4, &r);
    CHECK(r.nVoices == 1);
    CHECK(r.targetMidi[0] == 65);

    /* Extrem tief/hoch: Ziele bleiben in C0..C8, Faktoren endlich.
     * WP-81e: das interne Fenster ist -3..+4 Oktaven (0.125 .. 16.0). */
    for (vi = 0; vi < PL_HVOICE_COUNT; ++vi) {
        pl_harmony_init(&st);
        pl_harmony_resolve_grid(&st, -20.0f, mask, 0, -1,
                                (PL_HarmonyVoicing)vi, 0, PL_MAX_VOICES, &r);
        for (v = 0; v < r.nVoices; ++v) {
            CHECK(r.targetMidi[v] >= 12 && r.targetMidi[v] <= 108);
            CHECK(isfinite(r.factor[v]));
            CHECK(r.factor[v] >= 0.125f && r.factor[v] <= 16.0f);
        }
        pl_harmony_init(&st);
        pl_harmony_resolve_grid(&st, 140.0f, mask, 0, -1,
                                (PL_HarmonyVoicing)vi, 0, PL_MAX_VOICES, &r);
        for (v = 0; v < r.nVoices; ++v) {
            CHECK(r.targetMidi[v] >= 12 && r.targetMidi[v] <= 108);
            CHECK(isfinite(r.factor[v]));
            CHECK(r.factor[v] >= 0.125f && r.factor[v] <= 16.0f);
        }
    }

    /* NaN/Inf duerfen keinen unendlichen Zustand erzeugen. */
    pl_harmony_init(&st);
    pl_harmony_resolve_grid(&st, NAN, mask, 0, -1, PL_HVOICE_TRIAD_BASS,
                            0, 8, &r);
    CHECK(r.nVoices == 3);
    for (v = 0; v < r.nVoices; ++v) {
        CHECK(isfinite(r.factor[v]));
        CHECK(r.factor[v] >= 0.125f && r.factor[v] <= 16.0f);
    }
    pl_harmony_resolve_grid(&st, INFINITY, mask, 0, -1, PL_HVOICE_TRIAD_BASS,
                            0, 8, &r);
    for (v = 0; v < r.nVoices; ++v) {
        CHECK(isfinite(r.factor[v]));
        CHECK(r.factor[v] >= 0.125f && r.factor[v] <= 16.0f);
    }
}

/* WP-81a Smooth-Fix: Zufuhr in Blockgroessen (256 Samples @ 48 kHz ~ 5.33 ms). */
static void feed_dt(PL_HarmonyState* st, float midi, float dtMs, int voiced,
                    int n, PL_HarmonyResult* out)
{
    int i;
    for (i = 0; i < n; ++i)
        pl_harmony_resolve_grid_dt(st, midi,
                                   pl_harmony_scale_mask(0, PL_HSCALE_MAJOR),
                                   0, -1, PL_HVOICE_THIRD_ABOVE, 0, 4,
                                   dtMs, voiced, out);
}

static void test_h6_onset_overshoot(void)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;

    printf("H6 - Onset-Entprellung (Ueberschwinger verworfen)\n");
    pl_harmony_init(&st);
    feed_dt(&st, 60.0f, 100.0f, 1, 1, &r);   /* C4 rasten */
    CHECK(st.initialized == 1 && st.lockedMidi == 60);

    /* 60 ms Silbenpause (12 x 5.33 ms). */
    feed_dt(&st, 60.0f, 5.33f, 0, 12, &r);
    CHECK(st.onsetPending == 1);
    CHECK(st.lockedMidi == 60);

    /* 16 ms C#4-Ueberschwinger am Ansatz (3 x 5.33 ms). */
    feed_dt(&st, 61.0f, 5.33f, 1, 3, &r);
    CHECK(st.lockedMidi == 60);

    /* Danach stabile C4-Silbe: Ueberschwinger wird nie uebernommen. */
    feed_dt(&st, 60.0f, 5.33f, 1, 10, &r);
    CHECK(st.lockedMidi == 60);
    CHECK(st.onsetPending == 0);
}

static void test_h7_note_transition(void)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    int i, commitBlock = -1;

    printf("H7 - Notenwechsel erst nach 28 ms\n");
    pl_harmony_init(&st);
    feed_dt(&st, 60.0f, 100.0f, 1, 1, &r);   /* C4 rasten */
    CHECK(st.lockedMidi == 60);

    for (i = 0; i < 8; ++i) {
        feed_dt(&st, 62.0f, 5.33f, 1, 1, &r);   /* D4 */
        if (commitBlock < 0) {
            if (st.lockedMidi == 62)
                commitBlock = i;
            else
                CHECK(st.lockedMidi == 60);
        }
    }
    /* Commit beim 6. Block: 6 x 5.33 ms = 32 ms >= 28 ms, davor < 28 ms. */
    CHECK(commitBlock == 5);
    CHECK(st.lockedMidi == 62);
}

static void test_h8_glitch_rejection(void)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;

    printf("H8 - Kurzer Glitch mitten in der Note\n");
    pl_harmony_init(&st);
    feed_dt(&st, 60.0f, 100.0f, 1, 1, &r);   /* C4 rasten */
    CHECK(st.lockedMidi == 60);

    /* 16 ms E4-Spike (3 x 5.33 ms), dann zurueck auf C4. */
    feed_dt(&st, 64.0f, 5.33f, 1, 3, &r);
    CHECK(st.lockedMidi == 60);
    feed_dt(&st, 60.0f, 5.33f, 1, 10, &r);
    CHECK(st.lockedMidi == 60);
}

/* WP-81c: Hilfsaufruf mit vollstaendiger Konfiguration. */
static void resolve_cfg(PL_HarmonyState* st, float midi, uint16_t mask,
                        int rootPc, int bassPc, PL_HarmonyVoicing v,
                        int chordGrid, float snap, float pull, int avoid,
                        const uint8_t* slots, float dtMs,
                        PL_HarmonyResult* out)
{
    PL_HarmonyConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = mask;
    cfg.rootPc = rootPc;
    cfg.bassPc = bassPc;
    cfg.isChordGrid = chordGrid;
    cfg.voicing = v;
    cfg.snapPct = snap;
    cfg.pullSec = pull;
    cfg.avoidLead = avoid;
    cfg.maxVoices = PL_MAX_VOICES;
    if (slots != NULL)
        memcpy(cfg.customSlots, slots, PL_HARMONY_MAX_CUSTOM_SLOTS);
    pl_harmony_resolve_ex(st, midi, &cfg, dtMs, 1, out);
}

/* WP-116: wie resolve_cfg, aber mit freiem Max-Voices-Budget. */
static void resolve_cfg_voices(PL_HarmonyState* st, float midi, uint16_t mask,
                               int rootPc, int bassPc, PL_HarmonyVoicing v,
                               int chordGrid, float snap, float pull,
                               int avoid, const uint8_t* slots,
                               int maxVoices, float dtMs,
                               PL_HarmonyResult* out)
{
    PL_HarmonyConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = mask;
    cfg.rootPc = rootPc;
    cfg.bassPc = bassPc;
    cfg.isChordGrid = chordGrid;
    cfg.voicing = v;
    cfg.snapPct = snap;
    cfg.pullSec = pull;
    cfg.avoidLead = avoid;
    cfg.maxVoices = maxVoices;
    if (slots != NULL)
        memcpy(cfg.customSlots, slots, PL_HARMONY_MAX_CUSTOM_SLOTS);
    pl_harmony_resolve_ex(st, midi, &cfg, dtMs, 1, out);
}

static int find_role(const PL_HarmonyResult* r, uint8_t role, int* note)
{
    int v;
    for (v = 0; v < r->nVoices; ++v) {
        if (r->role[v] == role) {
            if (note != NULL)
                *note = r->targetMidi[v];
            return v;
        }
    }
    return -1;
}

static void test_h9_register_bass(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    PL_HarmonyState st;
    PL_HarmonyResult r;
    int bassV = -1, bassNote = -1, firstBass = -1;

    printf("H9 - Festes Bass-Register bleibt melodieunabhaengig\n");
    pl_harmony_init(&st);
    resolve_cfg(&st, 48.0f, cMajor, 0, -1, PL_HVOICE_SATB_CHOIR, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.nVoices == 4);
    bassV = find_role(&r, PL_HROLE_BASS, &bassNote);
    CHECK(bassV >= 0);
    CHECK(bassNote >= 31 && bassNote <= 50);
    CHECK((bassNote % 12 + 12) % 12 == 0);
    firstBass = bassNote;

    /* Melodie springt C3 -> G4: der Bass bleibt im G1..D3-Fach. WP-81e:
     * Im Scale-Modus folgt er dem abgeleiteten Dreiklangs-Grundton (G). */
    resolve_cfg(&st, 67.0f, cMajor, 0, -1, PL_HVOICE_SATB_CHOIR, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.nVoices == 4);
    bassV = find_role(&r, PL_HROLE_BASS, &bassNote);
    CHECK(bassV >= 0);
    CHECK(bassNote >= 31 && bassNote <= 50);
    CHECK(bassNote != firstBass);
    CHECK(((bassNote % 12) + 12) % 12 == 7);   /* G */

    /* Bass + Close: derselbe verankerte Bass. */
    pl_harmony_init(&st);
    resolve_cfg(&st, 48.0f, cMajor, 0, -1, PL_HVOICE_BASS_CLOSE, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.nVoices == 3);
    bassV = find_role(&r, PL_HROLE_BASS, &bassNote);
    CHECK(bassV >= 0);
    CHECK(bassNote >= 31 && bassNote <= 50);
    resolve_cfg(&st, 67.0f, cMajor, 0, -1, PL_HVOICE_BASS_CLOSE, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    bassV = find_role(&r, PL_HROLE_BASS, &bassNote);
    CHECK(bassV >= 0);
    CHECK(bassNote >= 31 && bassNote <= 50);
}

static void test_h10_three_tenors(void)
{
    const uint16_t cTriad = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
    const uint16_t fTriad = (uint16_t)((1u << 0) | (1u << 5) | (1u << 9));
    PL_HarmonyState st;
    PL_HarmonyResult r;
    int prev[3], v;

    printf("H10 - 3 Tenors: distinkte Akkordtoene und Voice-Leading\n");
    pl_harmony_init(&st);
    resolve_cfg(&st, 60.0f, cTriad, 0, -1, PL_HVOICE_THREE_TENORS, 1,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.nVoices == 3);
    for (v = 0; v < 3; ++v) {
        CHECK(r.targetMidi[v] >= 45 && r.targetMidi[v] <= 65);
        CHECK((cTriad & (uint16_t)(1u << (r.targetMidi[v] % 12))) != 0);
        if (v > 0)
            CHECK(r.targetMidi[v - 1] < r.targetMidi[v]);
        prev[v] = r.targetMidi[v];
    }

    /* Wechsel auf F-Dur: minimale Bewegung, gemeinsamer Ton C bleibt. */
    resolve_cfg(&st, 60.0f, fTriad, 5, -1, PL_HVOICE_THREE_TENORS, 1,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.nVoices == 3);
    for (v = 0; v < 3; ++v) {
        CHECK((fTriad & (uint16_t)(1u << (r.targetMidi[v] % 12))) != 0);
        CHECK(abs(r.targetMidi[v] - prev[v]) <= 2);
    }
    CHECK(r.targetMidi[0] == prev[0]);   /* gemeinsamer Ton C3 */
}

static void test_h11_avoid_lead(void)
{
    const uint16_t cTriad = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
    PL_HarmonyState st;
    PL_HarmonyResult r;
    int v;

    printf("H11 - Avoid Lead haelt die Choir-Stimmen von der Melodie\n");
    pl_harmony_init(&st);
    resolve_cfg(&st, 60.0f, cTriad, 0, -1, PL_HVOICE_SATB_CHOIR, 1,
                100.0f, 0.0f, 1, NULL, 100.0f, &r);
    CHECK(r.nVoices == 4);
    for (v = 0; v < r.nVoices; ++v) {
        CHECK(r.targetMidi[v] != 60);
        CHECK((cTriad & (uint16_t)(1u << (r.targetMidi[v] % 12))) != 0);
    }
}

static void test_h12_custom_choir(void)
{
    const uint16_t cTriad = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
    const uint8_t slots[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
        PL_HSLOT_BASS, PL_HSLOT_TENOR, PL_HSLOT_TENOR, PL_HSLOT_OFF,
        PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
        PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
        PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF
    };
    PL_HarmonyState st;
    PL_HarmonyResult r;
    int v, nBass = 0, nTenor = 0, t0 = -1, t1 = -1;

    printf("H12 - Custom Choir: [Bass, Tenor, Tenor, Off]\n");
    pl_harmony_init(&st);
    resolve_cfg(&st, 60.0f, cTriad, 0, -1, PL_HVOICE_CUSTOM_CHOIR, 1,
                100.0f, 0.0f, 0, slots, 100.0f, &r);
    CHECK(r.nVoices == 3);
    for (v = 0; v < r.nVoices; ++v) {
        if (r.role[v] == PL_HROLE_BASS) {
            ++nBass;
            CHECK(r.targetMidi[v] >= 31 && r.targetMidi[v] <= 50);
        } else if (r.role[v] == PL_HROLE_TENOR) {
            ++nTenor;
            CHECK(r.targetMidi[v] >= 45 && r.targetMidi[v] <= 65);
            if (t0 < 0)
                t0 = r.targetMidi[v];
            else
                t1 = r.targetMidi[v];
        }
    }
    CHECK(nBass == 1);
    CHECK(nTenor == 2);
    CHECK(t0 >= 0 && t1 >= 0 && t0 != t1);
}

/* Abweichung des Faktors von der Zielnote in Halbtoenen. */
static double kept_semitones(float factor, float input, int target)
{
    return 12.0 * log((double)factor) / log(2.0)
         - ((double)target - (double)input);
}

static void test_h13_snap_pull(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    PL_HarmonyState st;
    PL_HarmonyResult r;
    double kept;
    int i;

    printf("H13 - Pitch Snap Blend und Pitch Pull Gravity\n");

    /* Snap 0/50/100 %: +30 Cent bleiben zu 100/50/0 % erhalten. */
    pl_harmony_init(&st);
    resolve_cfg(&st, 60.3f, cMajor, 0, -1, PL_HVOICE_THIRD_ABOVE, 0,
                0.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.targetMidi[0] == 64);
    kept = kept_semitones(r.factor[0], 60.3f, 64);
    CHECK(close_enough(kept, 0.3, 1e-3));

    pl_harmony_init(&st);
    resolve_cfg(&st, 60.3f, cMajor, 0, -1, PL_HVOICE_THIRD_ABOVE, 0,
                50.0f, 0.0f, 0, NULL, 100.0f, &r);
    kept = kept_semitones(r.factor[0], 60.3f, 64);
    CHECK(close_enough(kept, 0.15, 1e-3));

    pl_harmony_init(&st);
    resolve_cfg(&st, 60.3f, cMajor, 0, -1, PL_HVOICE_THIRD_ABOVE, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    kept = kept_semitones(r.factor[0], 60.3f, 64);
    CHECK(close_enough(kept, 0.0, 1e-3));

    /* Pull 1 s: Ansatz folgt +30 ct, nach 3 s auf < 3 ct gezogen. */
    pl_harmony_init(&st);
    resolve_cfg(&st, 60.3f, cMajor, 0, -1, PL_HVOICE_THIRD_ABOVE, 0,
                0.0f, 1.0f, 0, NULL, 100.0f, &r);
    kept = kept_semitones(r.factor[0], 60.3f, 64);
    CHECK(close_enough(kept, 0.3, 1e-3));
    for (i = 0; i < 600; ++i)
        resolve_cfg(&st, 60.3f, cMajor, 0, -1, PL_HVOICE_THIRD_ABOVE, 0,
                    0.0f, 1.0f, 0, NULL, 5.33f, &r);
    kept = kept_semitones(r.factor[0], 60.3f, 64);
    CHECK(fabs(kept) < 0.03);

    /* Nach dem Einziehen bleibt ein schnelles 6-Hz-Vibrato > 75 % erhalten. */
    {
        double mn = 1e9, mx = -1e9;
        for (i = 0; i < 200; ++i) {
            const double t = (double)i * 0.00533;
            const float midi = (float)(60.3 + 0.2
                               * sin(2.0 * 3.141592653589793 * 6.0 * t));
            resolve_cfg(&st, midi, cMajor, 0, -1, PL_HVOICE_THIRD_ABOVE, 0,
                        0.0f, 1.0f, 0, NULL, 5.33f, &r);
            kept = kept_semitones(r.factor[0], midi, 64);
            if (kept < mn) mn = kept;
            if (kept > mx) mx = kept;
        }
        CHECK((mx - mn) * 0.5 > 0.15);
    }
}

static void test_h14_big_choir_pan(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    const uint8_t slots[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
        PL_HSLOT_BASS, PL_HSLOT_TENOR, PL_HSLOT_ALTO, PL_HSLOT_SOPRANO,
        PL_HSLOT_BASS, PL_HSLOT_TENOR, PL_HSLOT_OFF, PL_HSLOT_OFF,
        PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
        PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF
    };
    PL_HarmonyState st;
    PL_HarmonyResult r;
    int v, nBass = 0, nTenor = 0, nAlto = 0, nSoprano = 0;
    int bassV, tenorV, altoV, sopV;
    float sum = 0.0f, maxSoprano = 0.0f, bassMax = 0.0f;

    printf("H14 - Big Choir (8v), 8 Custom-Slots und Center-Bass-Panning\n");

    pl_harmony_init(&st);
    resolve_cfg(&st, 60.0f, cMajor, 0, -1, PL_HVOICE_BIG_CHOIR_8V, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.nVoices == 8);
    for (v = 0; v < r.nVoices; ++v) {
        switch (r.role[v]) {
        case PL_HROLE_BASS:
            ++nBass;
            CHECK(r.targetMidi[v] >= 31 && r.targetMidi[v] <= 50);
            if (fabsf(r.pan[v]) > bassMax)
                bassMax = fabsf(r.pan[v]);
            break;
        case PL_HROLE_TENOR:
            ++nTenor;
            CHECK(r.targetMidi[v] >= 45 && r.targetMidi[v] <= 65);
            break;
        case PL_HROLE_ALTO:
            ++nAlto;
            CHECK(r.targetMidi[v] >= 53 && r.targetMidi[v] <= 74);
            break;
        case PL_HROLE_SOPRANO:
            ++nSoprano;
            CHECK(r.targetMidi[v] >= 60 && r.targetMidi[v] <= 89);
            if (fabsf(r.pan[v]) > maxSoprano)
                maxSoprano = fabsf(r.pan[v]);
            break;
        default:
            CHECK(0);
            break;
        }
        sum += r.pan[v];
    }
    CHECK(nBass == 2 && nTenor == 2 && nAlto == 2 && nSoprano == 2);
    CHECK(bassMax <= 0.16f);
    CHECK(fabs((double)sum) < 1e-4);
    CHECK(fabs((double)maxSoprano - 1.0) < 1e-4);

    /* SATB: Bass mittig, Tenor/Alt gegenlaeufig, Sopran mittig. */
    pl_harmony_init(&st);
    resolve_cfg(&st, 60.0f, cMajor, 0, -1, PL_HVOICE_SATB_CHOIR, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.nVoices == 4);
    bassV  = find_role(&r, PL_HROLE_BASS, NULL);
    tenorV = find_role(&r, PL_HROLE_TENOR, NULL);
    altoV  = find_role(&r, PL_HROLE_ALTO, NULL);
    sopV   = find_role(&r, PL_HROLE_SOPRANO, NULL);
    CHECK(bassV >= 0 && tenorV >= 0 && altoV >= 0 && sopV >= 0);
    if (bassV >= 0 && tenorV >= 0 && altoV >= 0 && sopV >= 0) {
        CHECK(fabs((double)r.pan[bassV]) < 1e-6);
        CHECK(close_enough(r.pan[tenorV], -0.90, 1e-4));
        CHECK(close_enough(r.pan[altoV],   0.90, 1e-4));
        CHECK(fabs((double)r.pan[sopV]) < 1e-6);
    }

    /* Custom Choir mit sechs aktiven Slots. */
    pl_harmony_init(&st);
    resolve_cfg(&st, 60.0f, cMajor, 0, -1, PL_HVOICE_CUSTOM_CHOIR, 0,
                100.0f, 0.0f, 0, slots, 100.0f, &r);
    CHECK(r.nVoices == 6);
}

static int pc_of(int midi)
{
    return ((midi % 12) + 12) % 12;
}

/* WP-81e: Scale-Modus leitet aus der Melodie einen konsonanten
 * Stufendreiklang ab (I, ii, iii, IV, V, vi; V statt vii-dim). */
static void test_h15_scale_implied_triad(void)
{
    const uint16_t dMajor = mask_bits(2, 4, 6, 7, 9, 11, 1);
    PL_HarmonyState st;
    PL_HarmonyResult r;
    int v, n;

    printf("H15 - Scale-Modus: abgeleiteter Stufendreiklang (Gospel SATB)\n");

    /* D3 -> strikt D-Dur {D, F#, A}; kein E und kein C#. */
    pl_harmony_init(&st);
    resolve_cfg(&st, 50.0f, dMajor, 2, -1, PL_HVOICE_GOSPEL_SATB, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.nVoices == 4);
    for (v = 0; v < r.nVoices; ++v) {
        const int pc = pc_of(r.targetMidi[v]);
        CHECK(pc == 2 || pc == 6 || pc == 9);
    }

    /* G3 -> der ganze Chor wandert nach G-Dur {G, B, D}. */
    resolve_cfg(&st, 55.0f, dMajor, 2, -1, PL_HVOICE_GOSPEL_SATB, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    n = r.nVoices;
    CHECK(n == 4);
    for (v = 0; v < n; ++v) {
        const int pc = pc_of(r.targetMidi[v]);
        CHECK(pc == 7 || pc == 11 || pc == 2);
    }

    /* 7. Stufe (C#4) -> Dominante A-Dur {A, C#, E}, kein C#dim. */
    pl_harmony_init(&st);
    resolve_cfg(&st, 61.0f, dMajor, 2, -1, PL_HVOICE_GOSPEL_SATB, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    n = r.nVoices;
    CHECK(n == 4);
    for (v = 0; v < n; ++v) {
        const int pc = pc_of(r.targetMidi[v]);
        CHECK(pc == 9 || pc == 1 || pc == 4);
    }
}

/* WP-81e: Melodiesprung darf waehrend der 28-ms-Entprellung keinen
 * Pitch-Zacken erzeugen; die Faktoren folgen der LIVE-Eingangshoehe. */
static void test_h16_zero_spike(void)
{
    const uint16_t cTriad = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int targets[PL_MAX_VOICES];
    int v, n, i;

    printf("H16 - Kein Pitch-Zacken beim Melodiesprung (C4 -> E4)\n");

    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = cTriad;
    cfg.rootPc = 0;
    cfg.bassPc = -1;
    cfg.isChordGrid = 1;
    cfg.voicing = PL_HVOICE_SATB_CHOIR;
    cfg.snapPct = 100.0f;
    cfg.pullSec = 0.0f;
    cfg.avoidLead = 0;
    cfg.glideMs = 0.0f;
    cfg.motionPct = 0.0f;
    cfg.maxVoices = PL_MAX_VOICES;

    pl_harmony_init(&st);
    pl_harmony_resolve_ex(&st, 60.0f, &cfg, 100.0f, 1, &r);
    CHECK(r.nVoices == 4);
    n = r.nVoices;
    for (v = 0; v < n; ++v)
        targets[v] = r.targetMidi[v];

    /* Block 1 (5.33 ms) liegt mitten in der 28-ms-Entprellung: die
     * klingende Chornote darf nicht um 4 Halbtoene springen. */
    pl_harmony_resolve_ex(&st, 64.0f, &cfg, 5.33f, 1, &r);
    CHECK(st.lockedMidi == 60);
    for (v = 0; v < n; ++v) {
        const double outMidi = 64.0 + 12.0 * log2((double)r.factor[v]);
        CHECK(fabs(outMidi - (double)targets[v]) < 0.05);
    }

    /* Bis zum Commit und danach: Ausgang == geglaettete Zielnote. */
    for (i = 0; i < 20; ++i) {
        pl_harmony_resolve_ex(&st, 64.0f, &cfg, 5.33f, 1, &r);
        for (v = 0; v < n; ++v) {
            const double outMidi = 64.0 + 12.0 * log2((double)r.factor[v]);
            CHECK(fabs(outMidi - (double)st.smoothTargetMidi[v]) < 0.05);
        }
    }
    CHECK(st.lockedMidi == 64);
}

/* WP-81e: internes Fenster -3..+4 Oktaven (0.125 .. 16.0). */
static void test_h17_octave_range(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    const uint8_t sopOnly[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
        PL_HSLOT_SOPRANO, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
        PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
        PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
        PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF
    };
    PL_HarmonyState st;
    PL_HarmonyResult r;
    int v, bassV = -1, bassNote = -1;

    printf("H17 - -3..+4 Oktaven: Sopran C6 ueber C3 = 8.0x\n");

    pl_harmony_init(&st);
    /* Der Slot startet auf C6 (hoher Sopran) und soll dort bleiben. */
    st.initialized = 1;
    st.lockedMidi = 48;
    st.prevVoiceMidi[0] = 84;
    resolve_cfg(&st, 48.0f, cMajor, 0, -1, PL_HVOICE_CUSTOM_CHOIR, 0,
                100.0f, 0.0f, 0, sopOnly, 100.0f, &r);
    CHECK(r.nVoices == 1);
    CHECK(r.targetMidi[0] == 84);
    CHECK(close_enough((double)r.factor[0], 8.0, 1e-3));

    /* Sehr hohe Saengerin: der Bass bleibt im Fach und im Faktor-Fenster. */
    pl_harmony_init(&st);
    resolve_cfg(&st, 84.0f, cMajor, 0, -1, PL_HVOICE_SATB_CHOIR, 0,
                100.0f, 0.0f, 0, NULL, 100.0f, &r);
    CHECK(r.nVoices == 4);
    bassV = find_role(&r, PL_HROLE_BASS, &bassNote);
    CHECK(bassV >= 0);
    CHECK(bassNote >= 31 && bassNote <= 50);
    for (v = 0; v < r.nVoices; ++v) {
        CHECK(isfinite(r.factor[v]));
        CHECK(r.factor[v] >= 0.125f && r.factor[v] <= 16.0f);
    }
}

/* WP-81e: Choir Motion 0 % (Pad) vs. 100 % (Mitwandern). */
static void test_h18_choir_motion(void)
{
    const uint16_t cTriad = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int t0 = -1, a0 = -1, s0 = -1, b0 = -1;
    int t1 = -1, a1 = -1, s1 = -1, b1 = -1;

    printf("H18 - Choir Motion 0 %% (statisch) vs. 100 %% (mitwandernd)\n");

    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = cTriad;
    cfg.rootPc = 0;
    cfg.bassPc = -1;
    cfg.isChordGrid = 1;
    cfg.voicing = PL_HVOICE_SATB_CHOIR;
    cfg.snapPct = 100.0f;
    cfg.pullSec = 0.0f;
    cfg.avoidLead = 0;
    cfg.glideMs = 0.0f;
    cfg.maxVoices = PL_MAX_VOICES;

    /* 0 %: Tenor/Alt halten ihre Toene beim Sprung C3 -> C5. */
    cfg.motionPct = 0.0f;
    pl_harmony_init(&st);
    pl_harmony_resolve_ex(&st, 48.0f, &cfg, 100.0f, 1, &r);
    CHECK(r.nVoices == 4);
    (void)find_role(&r, PL_HROLE_TENOR, &t0);
    (void)find_role(&r, PL_HROLE_ALTO, &a0);
    (void)find_role(&r, PL_HROLE_SOPRANO, &s0);
    (void)find_role(&r, PL_HROLE_BASS, &b0);
    CHECK(t0 >= 0 && a0 >= 0 && s0 >= 0 && b0 >= 0);

    pl_harmony_resolve_ex(&st, 72.0f, &cfg, 100.0f, 1, &r);
    (void)find_role(&r, PL_HROLE_TENOR, &t1);
    (void)find_role(&r, PL_HROLE_ALTO, &a1);
    (void)find_role(&r, PL_HROLE_SOPRANO, &s1);
    (void)find_role(&r, PL_HROLE_BASS, &b1);
    CHECK(t1 == t0);
    CHECK(a1 == a0);
    CHECK(s1 == s0);
    CHECK(b1 >= 31 && b1 <= 50);

    /* 100 %: die Oberstimmen klettern mit, der Bass bleibt tief. */
    cfg.motionPct = 100.0f;
    pl_harmony_init(&st);
    pl_harmony_resolve_ex(&st, 48.0f, &cfg, 100.0f, 1, &r);
    (void)find_role(&r, PL_HROLE_TENOR, &t0);
    (void)find_role(&r, PL_HROLE_ALTO, &a0);
    (void)find_role(&r, PL_HROLE_SOPRANO, &s0);
    (void)find_role(&r, PL_HROLE_BASS, &b0);

    pl_harmony_resolve_ex(&st, 72.0f, &cfg, 100.0f, 1, &r);
    (void)find_role(&r, PL_HROLE_TENOR, &t1);
    (void)find_role(&r, PL_HROLE_ALTO, &a1);
    (void)find_role(&r, PL_HROLE_SOPRANO, &s1);
    (void)find_role(&r, PL_HROLE_BASS, &b1);
    CHECK(t1 > t0);
    CHECK(a1 > a0);
    CHECK(s1 > s0);
    CHECK(b1 >= 31 && b1 <= 50);
}

/* WP-82b: Ein 45-ms-Melodie-Dip auf demselben Akkord (G/B) darf die
 * Choir-Oberstimmen nicht umschalten. */
static void test_h19_choir_melody_dip(void)
{
    const uint16_t gOverB = (uint16_t)((1u << 7) | (1u << 11) | (1u << 2));
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int targets[PL_MAX_VOICES];
    int n, v, i, jumps = 0;
    const int dipBlocks = 15;   /* 15 x 3 ms = 45 ms */

    printf("H19 - Choir haelt bei 45-ms-Melodie-Dip (G/B, 72 %%)\n");

    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = gOverB;
    cfg.rootPc = 7;
    cfg.bassPc = 11;
    cfg.isChordGrid = 1;
    cfg.voicing = PL_HVOICE_SATB_CHOIR;
    cfg.snapPct = 100.0f;
    cfg.pullSec = 0.0f;
    cfg.avoidLead = 0;
    cfg.glideMs = 0.0f;
    cfg.motionPct = 72.0f;
    cfg.maxVoices = PL_MAX_VOICES;

    memset(&r, 0, sizeof(r));
    pl_harmony_init(&st);
    pl_harmony_resolve_ex(&st, 62.0f, &cfg, 100.0f, 1, &r);
    CHECK(r.nVoices == 4);
    n = r.nVoices;
    for (v = 0; v < n; ++v)
        targets[v] = r.targetMidi[v];

    /* D4 -> C#4 fuer 45 ms ... */
    for (i = 0; i < dipBlocks; ++i) {
        pl_harmony_resolve_ex(&st, 61.0f, &cfg, 3.0f, 1, &r);
        for (v = 0; v < n; ++v)
            if (r.targetMidi[v] != targets[v])
                ++jumps;
    }
    /* ... und zurueck auf D4 (nochmals 45 ms). */
    for (i = 0; i < dipBlocks; ++i) {
        pl_harmony_resolve_ex(&st, 62.0f, &cfg, 3.0f, 1, &r);
        for (v = 0; v < n; ++v)
            if (r.targetMidi[v] != targets[v])
                ++jumps;
    }
    CHECK(jumps == 0);
}

/* WP-91: klingende Harmonie-Tonhoehe aus Live-Eingang und Faktor. */
static double out_pitch_midi(float inputMidiF, float factor)
{
    return (double)inputMidiF + 12.0 * log((double)factor) / log(2.0);
}

static void wp91_make_cfg(PL_HarmonyConfig* cfg, uint16_t mask, int chord,
                          float snap, float glide, int portamento,
                          PL_HarmonyVoicing voicing)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->gridMask = mask;
    cfg->rootPc = 0;
    cfg->bassPc = -1;
    cfg->isChordGrid = chord;
    cfg->voicing = voicing;
    cfg->snapPct = snap;
    cfg->glideMs = glide;
    /* WP-92b: Glide greift nur mit aktivem Portamento (Off snappt). */
    cfg->portamentoMode = portamento;
    cfg->maxVoices = PL_MAX_VOICES;
}

/* Direkter Notenwechsel (kein chromatischer Zwischenschritt). */
static void wp91_direct_metrics(const PL_HarmonyConfig* cfg, float from,
                                float to, double* dip, double* blockDrop,
                                double* finalOut)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    const float dtMs = 2.67f;
    double maxOut = -1.0e30, prev = 0.0;
    int first = 1, i;

    *dip = 0.0;
    *blockDrop = 0.0;
    pl_harmony_init(&st);
    for (i = 0; i < 300; ++i)
        pl_harmony_resolve_ex(&st, from, cfg, dtMs, 1, &r);
    for (i = 0; i < 400; ++i) {
        double o;
        pl_harmony_resolve_ex(&st, to, cfg, dtMs, 1, &r);
        o = out_pitch_midi(to, r.factor[0]);
        if (first) {
            maxOut = o;
            first = 0;
        } else {
            if (o > maxOut) maxOut = o;
            if (maxOut - o > *dip) *dip = maxOut - o;
            if (prev - o > *blockDrop) *blockDrop = prev - o;
        }
        prev = o;
    }
    if (finalOut != NULL)
        *finalOut = prev;
}

/* Langsames chromatisches Glissando D3 -> E4 (0,02 HT pro 2,67-ms-Block). */
static void wp91_gliss_metrics(const PL_HarmonyConfig* cfg, double* dip,
                               double* blockDrop)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    const float dtMs = 2.67f;
    double maxOut = -1.0e30, prev = 0.0;
    int first = 1, i;

    *dip = 0.0;
    *blockDrop = 0.0;
    pl_harmony_init(&st);
    for (i = 0; i < 300; ++i)
        pl_harmony_resolve_ex(&st, 50.0f, cfg, dtMs, 1, &r);
    for (i = 0; i <= 700; ++i) {
        const float m = 50.0f + 0.02f * (float)i;
        double o;
        pl_harmony_resolve_ex(&st, m, cfg, dtMs, 1, &r);
        o = out_pitch_midi(m, r.factor[0]);
        if (first) {
            maxOut = o;
            first = 0;
        } else {
            if (o > maxOut) maxOut = o;
            if (maxOut - o > *dip) *dip = maxOut - o;
            if (prev - o > *blockDrop) *blockDrop = prev - o;
        }
        prev = o;
    }
}

static void test_h20_wp91_scale_glide(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    const uint16_t cTriad = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
    PL_HarmonyConfig cfg;
    double dip, blockDrop, finalOut, maxAbove, oldTarget;
    int i, si, gi, mi, committed;

    printf("H20 - WP-91: Scale-Glide ohne Rueckwaerts-Schlenker\n");

    /* 1) Gleiches diatonisches Intervall (Terz darunter bleibt -3 HT):
     *    direkter Notenwechsel C4->D4 und F4->G4, Snap 0/50 %, Glide 0/80 ms.
     *    WP-92b: Glide 0 mit Off/Always snappt, Glide 80 mit Legato/Always
     *    gleitet - in beiden Faellen ohne Rueckwaerts-Schlenker. */
    {
        const float snaps[2] = { 0.0f, 50.0f };
        const float glides[2] = { 0.0f, 80.0f };
        const int modes[2][2] = {
            { PL_PORTAMENTO_OFF, PL_PORTAMENTO_ALWAYS },   /* Off/Always */
            { PL_PORTAMENTO_LEGATO, PL_PORTAMENTO_ALWAYS } /* Legato/Always */
        };
        for (si = 0; si < 2; ++si) {
            for (gi = 0; gi < 2; ++gi) {
                for (mi = 0; mi < 2; ++mi) {
                    wp91_make_cfg(&cfg, cMajor, 0, snaps[si], glides[gi],
                                  modes[gi][mi], PL_HVOICE_THIRD_BELOW);
                    wp91_direct_metrics(&cfg, 60.0f, 62.0f, &dip, &blockDrop, NULL);
                    CHECK(dip < 0.02 && blockDrop < 0.02);
                    wp91_direct_metrics(&cfg, 65.0f, 67.0f, &dip, &blockDrop, NULL);
                    CHECK(dip < 0.02 && blockDrop < 0.02);
                }
            }
        }
    }

    /* 2) Volles C-Dur-Glissando D3 -> E4 inkl. Terzwechsel (-3 <-> -4 HT).
     *    Der Intervallwechsel selbst verursacht einen kleinen, musikalisch
     *    gewollten Hoehenversatz; entscheidend ist der verschwundene
     *    instantane Sprung (vorher ~0.98 HT pro Block). */
    /* WP-92b: Glide 0 + Off snappt (der Intervallwechsel darf springen);
     * die weichen Schwellen gelten fuer Portamento Legato mit 22/80 ms. */
    wp91_make_cfg(&cfg, cMajor, 0, 0.0f, 0.0f, PL_PORTAMENTO_OFF,
                  PL_HVOICE_THIRD_BELOW);
    wp91_gliss_metrics(&cfg, &dip, &blockDrop);
    printf("  (gliss snap 0/glide 0 Off: dip %.3f, block %.3f)\n", dip, blockDrop);
    /* WP-117 S3: 25-ms-Intervall-Portamento glaettet den Intervallwechsel
     * auch dann, wenn Portamento = Off und Glide = 0 ms sind. */
    CHECK(blockDrop < 0.15);
    /* Gegenprobe: Pitch Snap = 100 % + Glide 0 snappt weiterhin sofort.
     * Abwaerts-Sprung G4 -> C4: das Ziel faellt beim Commit hart um mehrere
     * Halbtoene (blockDrop), waehrend Snap < 100 % das Intervall glaettet. */
    wp91_make_cfg(&cfg, cMajor, 0, 100.0f, 0.0f, PL_PORTAMENTO_OFF,
                  PL_HVOICE_THIRD_BELOW);
    wp91_direct_metrics(&cfg, 67.0f, 60.0f, &dip, &blockDrop, NULL);
    printf("  (direct snap 100/glide 0 Off: dip %.3f, block %.3f)\n", dip,
           blockDrop);
    CHECK(blockDrop > 0.50);

    wp91_make_cfg(&cfg, cMajor, 0, 0.0f, 22.0f, PL_PORTAMENTO_LEGATO,
                  PL_HVOICE_THIRD_BELOW);
    wp91_gliss_metrics(&cfg, &dip, &blockDrop);
    printf("  (gliss snap 0/glide 22 Legato: dip %.3f, block %.3f)\n", dip, blockDrop);
    CHECK(dip < 0.60 && blockDrop < 0.12);

    wp91_make_cfg(&cfg, cMajor, 0, 0.0f, 80.0f, PL_PORTAMENTO_LEGATO,
                  PL_HVOICE_THIRD_BELOW);
    wp91_gliss_metrics(&cfg, &dip, &blockDrop);
    printf("  (gliss snap 0/glide 80 Legato: dip %.3f, block %.3f)\n", dip, blockDrop);
    CHECK(dip < 0.15 && blockDrop < 0.03);

    wp91_make_cfg(&cfg, cMajor, 0, 50.0f, 22.0f, PL_PORTAMENTO_LEGATO,
                  PL_HVOICE_THIRD_BELOW);
    wp91_gliss_metrics(&cfg, &dip, &blockDrop);
    printf("  (gliss snap 50/glide 22 Legato: dip %.3f, block %.3f)\n", dip, blockDrop);
    CHECK(dip < 0.35 && blockDrop < 0.12);

    wp91_make_cfg(&cfg, cMajor, 0, 50.0f, 80.0f, PL_PORTAMENTO_LEGATO,
                  PL_HVOICE_THIRD_BELOW);
    wp91_gliss_metrics(&cfg, &dip, &blockDrop);
    printf("  (gliss snap 50/glide 80 Legato: dip %.3f, block %.3f)\n", dip, blockDrop);
    CHECK(dip < 0.05 && blockDrop < 0.03);

    /* 3) Weiter Melodiesprung C4 -> G4 mit Snap 100 %: kein Zacken, und die
     *    Stimme landet exakt auf dem diatonischen Terz-Ziel E4. */
    wp91_make_cfg(&cfg, cMajor, 0, 100.0f, 0.0f, PL_PORTAMENTO_ALWAYS,
                  PL_HVOICE_THIRD_BELOW);
    wp91_direct_metrics(&cfg, 60.0f, 67.0f, &dip, &blockDrop, &finalOut);
    printf("  (leap snap 100: dip %.3f, final %.3f)\n", dip, finalOut);
    CHECK(dip < 0.05 && blockDrop < 0.05);
    CHECK(close_enough(finalOut, 64.0, 1e-3));

    /* 4) MIDI Chord unveraendert: die +-1-HT-Klemme bleibt aktiv, damit ein
     *    weiter Sprung die statische Akkordstimme waehrend der Entprellung
     *    nicht vom Akkord zieht. */
    wp91_make_cfg(&cfg, cTriad, 1, 50.0f, 0.0f, PL_PORTAMENTO_OFF,
                  PL_HVOICE_THIRD_BELOW);
    {
        PL_HarmonyState st;
        PL_HarmonyResult r;
        const float dtMs = 2.67f;
        committed = 0;
        maxAbove = -1.0e9;
        pl_harmony_init(&st);
        for (i = 0; i < 300; ++i)
            pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 1, &r);
        oldTarget = (double)r.targetMidi[0];
        for (i = 0; i < 300; ++i) {
            double o;
            pl_harmony_resolve_ex(&st, 67.0f, &cfg, dtMs, 1, &r);
            if (st.lockedMidi == 60) {
                o = out_pitch_midi(67.0f, r.factor[0]);
                if (o - oldTarget > maxAbove)
                    maxAbove = o - oldTarget;
            } else {
                committed = 1;
            }
        }
        CHECK(committed == 1);
        CHECK(maxAbove > 0.05);      /* Klemme greift (ohne Klemme ~3.5 HT) */
        CHECK(maxAbove <= 1.05);     /* hoechstens +-1 HT */
        CHECK(isfinite(r.factor[0]));
        CHECK((cTriad & (uint16_t)(1u << (((r.targetMidi[0] % 12) + 12) % 12)))
              != 0);
    }
}

/* ------------------------------------------------------------------ */
/* H21 - WP-92b: Zero-Glide & Portamento in Scale/MIDI Chord          */
/* ------------------------------------------------------------------ */

static void h21_make_cfg(PL_HarmonyConfig* cfg, int chord, float glide,
                         int portamento)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->gridMask = chord
        ? (uint16_t)((1u << 0) | (1u << 4) | (1u << 7))
        : mask_bits(0, 2, 4, 5, 7, 9, 11);
    cfg->rootPc = 0;
    cfg->bassPc = -1;
    cfg->isChordGrid = chord;
    cfg->voicing = PL_HVOICE_THIRD_BELOW;
    cfg->snapPct = 100.0f;
    cfg->glideMs = glide;
    cfg->portamentoMode = portamento;
    cfg->motionPct = 0.0f;
    cfg->maxVoices = PL_MAX_VOICES;
}

static void h21_settle(PL_HarmonyState* st, const PL_HarmonyConfig* cfg,
                       float midi, PL_HarmonyResult* out)
{
    int i;
    for (i = 0; i < 300; ++i)
        pl_harmony_resolve_ex(st, midi, cfg, 2.67f, 1, out);
}

static void h21_blocks(PL_HarmonyState* st, const PL_HarmonyConfig* cfg,
                       float midi, int n, PL_HarmonyResult* out)
{
    int i;
    for (i = 0; i < n; ++i)
        pl_harmony_resolve_ex(st, midi, cfg, 2.67f, 1, out);
}

/* Bis zum Commit der neuen Note fuettern; 1 = committed. */
static int h21_until_commit(PL_HarmonyState* st, const PL_HarmonyConfig* cfg,
                            float midi, PL_HarmonyResult* out)
{
    const int prev = st->lockedMidi;
    int i;
    for (i = 0; i < 400; ++i) {
        pl_harmony_resolve_ex(st, midi, cfg, 2.67f, 1, out);
        if (st->lockedMidi != prev)
            return 1;
    }
    return 0;
}

static double h21_out(const PL_HarmonyResult* r, float input)
{
    return out_pitch_midi(input, r->factor[0]);
}

static double h21_fraction(double from, double to, double v)
{
    if (fabs(to - from) < 1.0e-9)
        return 0.0;
    return (v - from) / (to - from);
}

/* Snap-Variante: Glide 0 (Always) und Portamento Off mit Glide 500. */
static void h21_snap_case(int chord, float glide, int portamento)
{
    PL_HarmonyConfig cfg;
    PL_HarmonyState st;
    PL_HarmonyResult r;
    double newTarget, atCommit, after;

    h21_make_cfg(&cfg, chord, glide, portamento);
    pl_harmony_init(&st);
    h21_settle(&st, &cfg, 60.0f, &r);
    if (!h21_until_commit(&st, &cfg, 67.0f, &r)) {
        CHECK(0);
        return;
    }
    newTarget = (double)r.targetMidi[0];
    atCommit = h21_out(&r, 67.0f);
    CHECK(fabs(atCommit - newTarget) < 0.001);
    pl_harmony_resolve_ex(&st, 67.0f, &cfg, 2.67f, 1, &r);
    after = h21_out(&r, 67.0f);
    /* Kein 22-ms-Nachlauf: der Wert bleibt auf dem Ziel. */
    CHECK(fabs(after - newTarget) < 0.001);
}

/* Glide-Variante Legato: weich ueber 500 ms, nach >150-ms-Pause Snap. */
static void h21_glide_case(int chord, int withPause)
{
    PL_HarmonyConfig cfg;
    PL_HarmonyState st;
    PL_HarmonyResult r;
    double oldTarget, newTarget, atCommit, at50, frac;

    h21_make_cfg(&cfg, chord, 500.0f, PL_PORTAMENTO_LEGATO);
    pl_harmony_init(&st);
    h21_settle(&st, &cfg, 60.0f, &r);
    oldTarget = h21_out(&r, 60.0f);

    /* Stimmlose Bloecke (voiced = 0) einschieben. */
    if (withPause) {
        int i;
        for (i = 0; i < 100; ++i)
            pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 0, &r);
    }

    if (!h21_until_commit(&st, &cfg, 67.0f, &r)) {
        CHECK(0);
        return;
    }
    newTarget = (double)r.targetMidi[0];
    atCommit = h21_out(&r, 67.0f);

    if (withPause) {
        /* Pause > 150 ms -> Legato snappt sofort auf die neue Harmonie. */
        CHECK(fabs(atCommit - newTarget) < 0.001);
        return;
    }

    CHECK(fabs(atCommit - oldTarget) < 0.1);
    h21_blocks(&st, &cfg, 67.0f, 19, &r);        /* ~50 ms */
    at50 = h21_out(&r, 67.0f);
    frac = h21_fraction(oldTarget, newTarget, at50);
    CHECK(frac > 0.05 && frac < 0.50);
    CHECK(fabs(at50 - oldTarget) > 0.5);
    CHECK(fabs(at50 - newTarget) > 1.0);
}

/* Always: nach 500-ms-Pause weiter gleiten. */
static void h21_always_case(int chord)
{
    PL_HarmonyConfig cfg;
    PL_HarmonyState st;
    PL_HarmonyResult r;
    double oldTarget, newTarget, atCommit, at50, atEnd, frac;
    int i;

    h21_make_cfg(&cfg, chord, 500.0f, PL_PORTAMENTO_ALWAYS);
    pl_harmony_init(&st);
    h21_settle(&st, &cfg, 60.0f, &r);
    oldTarget = h21_out(&r, 60.0f);
    for (i = 0; i < 188; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 0, &r);

    if (!h21_until_commit(&st, &cfg, 67.0f, &r)) {
        CHECK(0);
        return;
    }
    newTarget = (double)r.targetMidi[0];
    atCommit = h21_out(&r, 67.0f);
    CHECK(fabs(atCommit - oldTarget) < 0.5);

    h21_blocks(&st, &cfg, 67.0f, 19, &r);
    at50 = h21_out(&r, 67.0f);
    frac = h21_fraction(oldTarget, newTarget, at50);
    CHECK(frac > 0.02 && frac < 0.60);
    h21_blocks(&st, &cfg, 67.0f, 1900, &r);
    atEnd = h21_out(&r, 67.0f);
    CHECK(fabs(atEnd - newTarget) < 0.05);
}

/* H21e: End-to-End durch pl_instance inkl. uiVoiceFactor. */
static void h21_inst_fill_defaults(PL_ParamBlock* b, int src, float glide,
                                   int portamento)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
    b->value[PL_PARAM_PITCH_SOURCE] = (float)src;
    b->value[PL_PARAM_HARMONY_KEY] = 0.0f;
    b->value[PL_PARAM_HARMONY_SCALE] = 0.0f;
    b->value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_THIRD_BELOW;
    b->value[PL_PARAM_HARMONY_TRACK] = 100.0f;
    b->value[PL_PARAM_HARMONY_CHORD_HOLD] = 1.0f;
    b->value[PL_PARAM_GLIDE_MS] = glide;
    b->value[PL_PARAM_PORTAMENTO_MODE] = (float)portamento;
    b->value[PL_PARAM_A4] = 440.0f;
}

static void h21_inst_sine(float* buf, int n, float freq, double* phase)
{
    int i;
    for (i = 0; i < n; ++i) {
        *phase += 2.0 * 3.14159265358979323846 * (double)freq / 48000.0;
        if (*phase > 2.0 * 3.14159265358979323846)
            *phase -= 2.0 * 3.14159265358979323846;
        buf[i] = 0.25f * (float)sin(*phase);
    }
}

/* Rueckgabe: 1 = Commit gesehen; fCommit/fLate = uiVoiceFactor[0]. */
static int h21_inst_case(int src, float glide, int portamento,
                         float* fBefore, float* fCommit, float* fLate)
{
    enum { BLK = 256 };
    PL_Instance* s;
    PL_ParamBlock b;
    PL_MidiInEvent ev[3] = {0};

    PL_UiState ui;
    float in[BLK], o0[BLK], o1[BLK];
    const float* ip[2];
    float* op[2];
    double phase = 0.0;
    int i, block;

    if (fBefore == NULL || fCommit == NULL || fLate == NULL)
        return 0;
    h21_inst_fill_defaults(&b, src, glide, portamento);
    s = pl_instance_create();
    if (s == NULL)
        return 0;
    if (pl_instance_prepare(s, 48000, BLK, 2, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return 0;
    }

    memset(ev, 0, sizeof(ev));
    for (i = 0; i < 3; ++i) {
        ev[i].type = PL_MIDIIN_NOTE_ON;
        ev[i].channel = 1;
        ev[i].note = (i == 0) ? 60 : (i == 1 ? 64 : 67);
        ev[i].velocity = 100;
    }

    {
        static float inR[BLK];
        ip[0] = in;
        ip[1] = inR;
        op[0] = o0;
        op[1] = o1;
    }

    /* Phase 1: C4 singen, Akkord (Chord-Modus) einmal halten. */
    for (block = 0; block < 80; ++block) {
        h21_inst_sine(in, BLK, 261.625565f, &phase);
        pl_instance_begin_block(s, &b);
        /* WP-92b-Test: Der erste Block nach prepare verwirft den
         * Event-Zustand (Panik/RESYNC). Die Akkordtasten deshalb in den
         * ersten Bloecken erneut senden, danach halten (kein Note-Off). */
        pl_instance_process(s, ip, op, 2, 2, BLK,
                            (src == 5 && block < 10) ? ev : NULL,
                            (src == 5 && block < 10) ? 3 : 0,
                            NULL, 0, NULL);
    }
    pl_instance_get_ui(s, &ui);
    *fBefore = ui.voiceFactor[0];
    if (src == 5)
        printf("  (inst Chord: mask=0x%03x root=%d f0=%.1f voiced=%d act=%d)\n",
               (unsigned)ui.harmonyMask, ui.chordRootPc, (double)ui.f0,
               ui.voiced, ui.activeVoices);

    /* Phase 2: auf E4 wechseln. ~213 ms danach und nach 1,6 s messen. */
    for (i = 0; i < 40; ++i) {
        h21_inst_sine(in, BLK, 329.627557f, &phase);
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, ip, op, 2, 2, BLK, NULL, 0, NULL, 0, NULL);
    }
    pl_instance_get_ui(s, &ui);
    *fCommit = ui.voiceFactor[0];
    for (i = 0; i < 300; ++i) {
        h21_inst_sine(in, BLK, 329.627557f, &phase);
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, ip, op, 2, 2, BLK, NULL, 0, NULL, 0, NULL);
    }
    pl_instance_get_ui(s, &ui);
    *fLate = ui.voiceFactor[0];
    pl_instance_destroy(&s);
    return (*fBefore > 0.0f && *fCommit > 0.0f && *fLate > 0.0f) ? 1 : 0;
}

static void h21_instance_checks(void)
{
    const int srcs[2] = { 4, 5 };       /* Scale, MIDI Chord */
    int si, ok;

    for (si = 0; si < 2; ++si) {
        float before = 0.0f, commit = 0.0f, late = 0.0f;

        /* Portamento Off + Glide 500: nach 213 ms schon auf dem Ziel. */
        ok = h21_inst_case(srcs[si], 500.0f, PL_PORTAMENTO_OFF,
                           &before, &commit, &late);
        printf("  (inst src=%d Off: ok=%d before %.4f 213ms %.4f late %.4f)\n",
               srcs[si], ok, (double)before, (double)commit, (double)late);
        CHECK(ok);
        if (ok) {
            CHECK(fabs((double)commit - (double)late) < 0.005);
            CHECK(fabs((double)late - (double)before) > 0.01);
        }

        /* Legato + Glide 500: nach 213 ms noch zwischen alt und neu. */
        ok = h21_inst_case(srcs[si], 500.0f, PL_PORTAMENTO_LEGATO,
                           &before, &commit, &late);
        printf("  (inst src=%d Legato: ok=%d before %.4f 213ms %.4f late %.4f)\n",
               srcs[si], ok, (double)before, (double)commit, (double)late);
        CHECK(ok);
        if (ok) {
            CHECK(fabs((double)commit - (double)late) > 0.005);
            CHECK(fabs((double)commit - (double)before) > 0.005);
        }

        /* Glide 0: wie Off (sofort, kein 22-ms-Minimum). */
        ok = h21_inst_case(srcs[si], 0.0f, PL_PORTAMENTO_ALWAYS,
                           &before, &commit, &late);
        CHECK(ok);
        if (ok)
            CHECK(fabs((double)commit - (double)late) < 0.005);
    }
}

/* WP-100c: stufenloses Legato-Fenster - 32 ms Pause glidet bei 50 ms,
 * 107 ms Pause snappt. */
static void h21_custom_window_case(int chord)
{
    PL_HarmonyConfig cfg;
    PL_HarmonyState st;
    PL_HarmonyResult r;
    double oldTarget, newTarget, atCommit;
    int i;

    h21_make_cfg(&cfg, chord, 500.0f, 50);
    pl_harmony_init(&st);
    h21_settle(&st, &cfg, 60.0f, &r);
    oldTarget = h21_out(&r, 60.0f);
    for (i = 0; i < 12; ++i)            /* ~32 ms < 50 ms */
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 0, &r);
    if (!h21_until_commit(&st, &cfg, 67.0f, &r)) {
        CHECK(0);
        return;
    }
    atCommit = h21_out(&r, 67.0f);
    CHECK(fabs(atCommit - oldTarget) < 0.5);   /* 32 ms < 50 -> glide */

    h21_make_cfg(&cfg, chord, 500.0f, 50);
    pl_harmony_init(&st);
    h21_settle(&st, &cfg, 60.0f, &r);
    for (i = 0; i < 40; ++i)            /* ~107 ms > 50 ms */
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 0, &r);
    if (!h21_until_commit(&st, &cfg, 67.0f, &r)) {
        CHECK(0);
        return;
    }
    newTarget = (double)r.targetMidi[0];
    atCommit = h21_out(&r, 67.0f);
    CHECK(fabs(atCommit - newTarget) < 0.001); /* > 50 ms -> Snap */
}

static void test_h21_wp92b_harmony_portamento(void)
{
    int chord;

    printf("H21 - WP-92b/WP-100c: Glide 0 snappt, Portamento in Scale/Chord\n");
    for (chord = 0; chord < 2; ++chord) {
        h21_snap_case(chord, 0.0f, PL_PORTAMENTO_ALWAYS);  /* Glide 0 + Always */
        h21_snap_case(chord, 500.0f, PL_PORTAMENTO_OFF);   /* Off ignoriert Glide */
        h21_glide_case(chord, 0);           /* Legato, durchgehend */
        h21_glide_case(chord, 1);           /* Legato, 267-ms-Pause -> Snap */
        h21_always_case(chord);             /* Always, 500-ms-Pause -> Glide */
        h21_custom_window_case(chord);      /* 50-ms-Fenster: 32 ms/107 ms */
    }
    h21_instance_checks();
}

/* ------------------------------------------------------------------ */
/* H22 - WP-99c: kein Onset-Pitch-Zacken in Scale + Gospel SATB       */
/* ------------------------------------------------------------------ */

static void h22_make_cfg(PL_HarmonyConfig* cfg, float snap)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->gridMask = mask_bits(0, 2, 4, 5, 7, 9, 11); /* C-Dur */
    cfg->rootPc = 0;
    cfg->bassPc = -1;
    cfg->isChordGrid = 0;                            /* Scale */
    cfg->voicing = PL_HVOICE_GOSPEL_SATB;
    cfg->snapPct = snap;
    cfg->glideMs = 60.0f;
    cfg->portamentoMode = PL_PORTAMENTO_LEGATO;      /* Legato */
    cfg->maxVoices = PL_MAX_VOICES;
}

/* Frische Silbe nach 100-ms-Pause mit +-7-HT-Sprung. Waehrend der 24-ms-
 * Onset-Entprellung (lockedMidi noch alt) darf keine Stimme ueber die
 * Ziellage hinaus ausschlagen. */
static void h22_pause_leap(int up, float snap)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    const float dtMs = 2.67f;
    const float from = up ? 53.0f : 60.0f;
    const float to = up ? 60.0f : 53.0f;
    int oldT[PL_MAX_VOICES], newT[PL_MAX_VOICES];
    float rec[PL_MAX_VOICES][48];
    int recN[PL_MAX_VOICES];
    int v, n = 0, i, blocks = 0;

    for (v = 0; v < PL_MAX_VOICES; ++v)
        recN[v] = 0;
    h22_make_cfg(&cfg, snap);
    pl_harmony_init(&st);
    for (i = 0; i < 80; ++i)
        pl_harmony_resolve_ex(&st, from, &cfg, dtMs, 1, &r);
    n = r.nVoices;
    for (v = 0; v < n; ++v)
        oldT[v] = r.targetMidi[v];

    /* 100 ms stimmlos -> onsetPending. */
    for (i = 0; i < 40; ++i)
        pl_harmony_resolve_ex(&st, from, &cfg, dtMs, 0, &r);
    CHECK(st.onsetPending == 1);

    /* Neue Note: waehrend der Entprellung Ausgangstonhoehen mitschreiben. */
    for (i = 0; i < 40 && st.lockedMidi == (int)from; ++i) {
        pl_harmony_resolve_ex(&st, to, &cfg, dtMs, 1, &r);
        for (v = 0; v < n; ++v) {
            if (blocks < 48 && recN[v] < 48)
                rec[v][recN[v]++] = (float)out_pitch_midi(to, r.factor[v]);
        }
        ++blocks;
    }
    /* Nach dem Commit die neuen Ziele einsammeln. */
    for (i = 0; i < 20; ++i)
        pl_harmony_resolve_ex(&st, to, &cfg, dtMs, 1, &r);
    CHECK(st.lockedMidi == (int)lroundf(to));
    for (v = 0; v < n; ++v)
        newT[v] = r.targetMidi[v];

    /* Kein Ausschlag ueber max(alt, neu) + 0.5 HT bzw. unter min - 0.5 HT. */
    {
        int ok = 1;
        for (v = 0; v < n; ++v) {
            const float lo = (float)((oldT[v] < newT[v]) ? oldT[v] : newT[v])
                             - 0.5f;
            const float hi = (float)((oldT[v] > newT[v]) ? oldT[v] : newT[v])
                             + 0.5f;
            for (i = 0; i < recN[v]; ++i)
                if (rec[v][i] < lo || rec[v][i] > hi)
                    ok = 0;
        }
        CHECK(ok);
        printf("  (%s-Leap snap %.0f%%: %d Debounce-Bloecke geprueft)\n",
               up ? "Up" : "Down", (double)snap, blocks);
    }
}

static void test_h22_scale_onset_no_spike(void)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    const float dtMs = 2.67f;
    int oldT[PL_MAX_VOICES];
    int v, n, i;

    printf("H22 - WP-99c: Scale/Gospel SATB ohne Onset-Zacken\n");

    h22_pause_leap(1, 50.0f);
    h22_pause_leap(1, 85.0f);
    h22_pause_leap(0, 50.0f);
    h22_pause_leap(0, 85.0f);

    /* Legato-Sprung C4 -> G4 ohne Pause: die +-1-HT-Klemme muss den
     * Ausgang waehrend der 28-ms-Entprellung am alten Ziel halten. */
    h22_make_cfg(&cfg, 50.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 80; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 1, &r);
    n = r.nVoices;
    for (v = 0; v < n; ++v)
        oldT[v] = r.targetMidi[v];
    {
        int ok = 1, checked = 0;
        for (i = 0; i < 40 && st.lockedMidi == 60; ++i) {
            pl_harmony_resolve_ex(&st, 67.0f, &cfg, dtMs, 1, &r);
            for (v = 0; v < n; ++v) {
                const double out = out_pitch_midi(67.0f, r.factor[v]);
                if (fabs(out - (double)oldT[v]) > 1.05)
                    ok = 0;
            }
            ++checked;
        }
        CHECK(st.lockedMidi == 67);
        CHECK(ok);
        printf("  (Legato 60->67: %d Entprell-Bloecke, max +/-1.0 st)\n",
               checked);
    }
}

/* ------------------------------------------------------------------ */
/* WP-102 H23-H27                                                     */
/* ------------------------------------------------------------------ */

static void h23_make_cfg(PL_HarmonyConfig* cfg, uint16_t mask, int root,
                         int bass, int quality, float motion, int avoid,
                         int explicitBass)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->gridMask = mask;
    cfg->rootPc = root;
    cfg->bassPc = bass;
    cfg->isChordGrid = 1;
    cfg->voicing = PL_HVOICE_GOSPEL_SATB;
    cfg->snapPct = 100.0f;
    cfg->motionPct = motion;
    cfg->avoidLead = avoid;
    cfg->chordQuality = quality;
    cfg->explicitBass = explicitBass;
    cfg->maxVoices = PL_MAX_VOICES;
}

static int h23_all_notes_ok(const PL_HarmonyResult* r, uint16_t mask)
{
    int v;
    int ok = (r->nVoices == 4);
    for (v = 0; v < r->nVoices; ++v) {
        if (r->targetMidi[v] < 12 || r->targetMidi[v] > 108)
            ok = 0;
        if ((mask & (uint16_t)(1u << pc_of(r->targetMidi[v]))) == 0)
            ok = 0;
    }
    return ok;
}

static void test_h23_gospel_progression(void)
{
    static const uint16_t chords[7] = {
        (uint16_t)((1u << 0) | (1u << 4) | (1u << 7)),   /* C  */
        (uint16_t)((1u << 5) | (1u << 9) | (1u << 0)),   /* F  */
        (uint16_t)((1u << 7) | (1u << 11) | (1u << 2)),  /* G  */
        (uint16_t)((1u << 0) | (1u << 4) | (1u << 7)),   /* C  */
        (uint16_t)((1u << 4) | (1u << 8) | (1u << 11)),  /* E  */
        (uint16_t)((1u << 5) | (1u << 9) | (1u << 0)),   /* F  */
        (uint16_t)((1u << 4) | (1u << 8) | (1u << 11))   /* E  */
    };
    static const int roots[7] = { 0, 5, 7, 0, 4, 5, 4 };
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int prev[PL_MAX_VOICES];
    int ci, v, crossings = 0, bigJumps = 0, missing = 0;

    printf("H23 - Gospel SATB: C-F-G-C-E-F-E ohne Kreuzungen\n");

    pl_harmony_init(&st);
    for (ci = 0; ci < 7; ++ci) {
        h23_make_cfg(&cfg, chords[ci], roots[ci], roots[ci],
                     PL_CHORD_MAJ, 50.0f, 0, 0);
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 100.0f, 1, &r);
        if (!h23_all_notes_ok(&r, chords[ci]))
            ++missing;
        for (v = 1; v < r.nVoices; ++v)
            if (r.targetMidi[v] <= r.targetMidi[v - 1])
                ++crossings;
        if (ci > 0) {
            for (v = 1; v < r.nVoices; ++v)
                if (abs(r.targetMidi[v] - prev[v]) > 4)
                    ++bigJumps;
        }
        /* Grundton und Terz muessen im Satz vorkommen. */
        {
            int hasRoot = 0, hasThird = 0;
            const int third = (roots[ci] + 4) % 12;
            for (v = 0; v < r.nVoices; ++v) {
                if (pc_of(r.targetMidi[v]) == roots[ci]) hasRoot = 1;
                if (pc_of(r.targetMidi[v]) == third) hasThird = 1;
            }
            if (!hasRoot || !hasThird)
                ++missing;
        }
        for (v = 0; v < r.nVoices; ++v)
            prev[v] = r.targetMidi[v];
    }
    CHECK(crossings == 0);
    CHECK(bigJumps == 0);
    CHECK(missing == 0);

    /* 1- und 2-Noten-Eingaben: gueltige, kreu­zungsfreie Toene. */
    {
        const uint16_t one = (uint16_t)(1u << 0);
        const uint16_t two = (uint16_t)((1u << 0) | (1u << 7));
        PL_HarmonyConfig c2;
        pl_harmony_init(&st);
        h23_make_cfg(&c2, one, 0, 0, PL_CHORD_NOTE, 30.0f, 0, 0);
        pl_harmony_resolve_ex(&st, 60.0f, &c2, 100.0f, 1, &r);
        CHECK(h23_all_notes_ok(&r, one));
        for (v = 1; v < r.nVoices; ++v)
            CHECK(r.targetMidi[v] >= r.targetMidi[v - 1]);
        pl_harmony_init(&st);
        h23_make_cfg(&c2, two, 0, 0, PL_CHORD_5, 30.0f, 0, 0);
        pl_harmony_resolve_ex(&st, 60.0f, &c2, 100.0f, 1, &r);
        CHECK(h23_all_notes_ok(&r, two));
        for (v = 1; v < r.nVoices; ++v)
            CHECK(r.targetMidi[v] >= r.targetMidi[v - 1]);
    }
}

static void h24_vibrato_case(const char* tag, int chord, float center,
                             float amp, float hz, float motion, int avoid)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int prev[PL_MAX_VOICES];
    int i, v, n, switches = 0;

    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = chord ? (uint16_t)((1u << 0) | (1u << 4) | (1u << 7))
                         : mask_bits(0, 2, 4, 5, 7, 9, 11);
    cfg.rootPc = 0;
    cfg.bassPc = chord ? 0 : -1;
    cfg.isChordGrid = chord;
    cfg.voicing = PL_HVOICE_SATB_CHOIR;
    cfg.snapPct = 100.0f;
    cfg.motionPct = motion;
    cfg.avoidLead = avoid;
    cfg.chordQuality = PL_CHORD_MAJ;
    cfg.maxVoices = PL_MAX_VOICES;

    pl_harmony_init(&st);
    for (i = 0; i < 75; ++i)   /* ~200 ms einschwingen */
        pl_harmony_resolve_ex(&st, center, &cfg, 2.67f, 1, &r);
    n = r.nVoices;
    for (v = 0; v < n; ++v)
        prev[v] = r.targetMidi[v];
    for (i = 0; i < 1200; ++i) {   /* 3 s */
        const double t = (double)i * 0.00267;
        const float m = center
            + amp * (float)sin(2.0 * 3.141592653589793 * (double)hz * t);
        int ch = 0;
        pl_harmony_resolve_ex(&st, m, &cfg, 2.67f, 1, &r);
        for (v = 0; v < n; ++v)
            if (r.targetMidi[v] != prev[v])
                ch = 1;
        if (ch) {
            ++switches;
            for (v = 0; v < n; ++v)
                prev[v] = r.targetMidi[v];
        }
    }
    CHECK(switches == 0);
    printf("  (%s: %d Umschaltungen, Anker %d)\n", tag, switches,
           st.choirAnchorNote);
}

static void h24_step_case(float target)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int prev[PL_MAX_VOICES];
    int i, v, n, changes = 0, ghosts = 0;

    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = mask_bits(0, 2, 4, 5, 7, 9, 11);
    cfg.rootPc = 0;
    cfg.bassPc = -1;
    cfg.isChordGrid = 0;
    cfg.voicing = PL_HVOICE_SATB_CHOIR;
    cfg.snapPct = 100.0f;
    cfg.chordQuality = PL_CHORD_MAJ;
    cfg.maxVoices = PL_MAX_VOICES;
    pl_harmony_init(&st);
    for (i = 0; i < 100; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 1, &r);
    n = r.nVoices;
    for (v = 0; v < n; ++v)
        prev[v] = r.targetMidi[v];
    for (i = 0; i < 200; ++i) {
        int ch = 0;
        pl_harmony_resolve_ex(&st, target, &cfg, 2.67f, 1, &r);
        if (r.nVoices != n)
            ghosts = 1;
        for (v = 0; v < n; ++v)
            if (r.targetMidi[v] != prev[v])
                ch = 1;
        if (ch) {
            ++changes;
            for (v = 0; v < n; ++v)
                prev[v] = r.targetMidi[v];
        }
    }
    CHECK(changes == 1);
    CHECK(ghosts == 0);
    CHECK(st.choirAnchorNote == (int)lroundf(target));
}

/* WP-117: Scale-Schritt-Test mit frei waehlbarer Ausgangsnote und
 * erwarteter Anzahl Ankerwechsel (1 = echter diatonischer Schritt,
 * 0 = Overshoot muss verworfen werden). */
static void h24_step_from_case(float from, float target, int expectChanges)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int prev[PL_MAX_VOICES];
    int i, v, n, changes = 0, ghosts = 0;

    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = mask_bits(0, 2, 4, 5, 7, 9, 11);
    cfg.rootPc = 0;
    cfg.bassPc = -1;
    cfg.isChordGrid = 0;
    cfg.voicing = PL_HVOICE_SATB_CHOIR;
    cfg.snapPct = 100.0f;
    cfg.chordQuality = PL_CHORD_MAJ;
    cfg.maxVoices = PL_MAX_VOICES;
    pl_harmony_init(&st);
    for (i = 0; i < 100; ++i)
        pl_harmony_resolve_ex(&st, from, &cfg, 2.67f, 1, &r);
    n = r.nVoices;
    for (v = 0; v < n; ++v)
        prev[v] = r.targetMidi[v];
    for (i = 0; i < 200; ++i) {
        int ch = 0;
        pl_harmony_resolve_ex(&st, target, &cfg, 2.67f, 1, &r);
        if (r.nVoices != n)
            ghosts = 1;
        for (v = 0; v < n; ++v)
            if (r.targetMidi[v] != prev[v])
                ch = 1;
        if (ch) {
            ++changes;
            for (v = 0; v < n; ++v)
                prev[v] = r.targetMidi[v];
        }
    }
    CHECK(changes == expectChanges);
    CHECK(ghosts == 0);
    if (expectChanges > 0)
        CHECK(st.choirAnchorNote == (int)lroundf(target));
    else
        CHECK(st.choirAnchorNote == (int)lroundf(from));
}

static void test_h24_vibrato_immunity(void)
{
    printf("H24 - Vibrato-/Schiefgesang-Immunitaet\n");
    h24_vibrato_case("MIDI Chord +-55ct @5.5Hz", 1, 60.0f, 0.55f, 5.5f,
                     100.0f, 0);
    h24_vibrato_case("Scale +35ct +-55ct @5.5Hz", 0, 60.35f, 0.55f, 5.5f,
                     50.0f, 0);
    h24_vibrato_case("Scale +45ct +-65ct @4.5Hz avoid", 0, 60.45f, 0.65f,
                     4.5f, 100.0f, 1);
    h24_vibrato_case("Scale +-80ct @4.5Hz", 0, 60.0f, 0.80f, 4.5f, 0.0f, 0);

    /* WP-117: 61.0 (C#4) liegt in C4s Voronoi-Zone; darum hier ein echter
     * 1-Halbton-Skalenschritt E4 -> F4 sowie die Ablehnung eines scharfen
     * C4-Overshoots (60.85 muss auf C4 bleiben). */
    h24_step_from_case(64.0f, 65.0f, 1);
    h24_step_from_case(60.0f, 60.85f, 0);
    h24_step_case(62.0f);
    h24_step_case(67.0f);
}

static void h25_measure(float motion, int explicitBass, int* b0, int* b1,
                        int* upperDelta)
{
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int a[PL_MAX_VOICES], v;

    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
    cfg.rootPc = 0;
    cfg.bassPc = 0;
    cfg.isChordGrid = 1;
    cfg.voicing = PL_HVOICE_SATB_CHOIR;
    cfg.snapPct = 100.0f;
    cfg.motionPct = motion;
    cfg.chordQuality = PL_CHORD_MAJ;
    cfg.explicitBass = explicitBass;
    cfg.maxVoices = PL_MAX_VOICES;

    pl_harmony_init(&st);
    pl_harmony_resolve_ex(&st, 60.0f, &cfg, 100.0f, 1, &r);
    for (v = 0; v < r.nVoices; ++v)
        a[v] = r.targetMidi[v];
    pl_harmony_resolve_ex(&st, 67.0f, &cfg, 100.0f, 1, &r);
    *b0 = a[0];
    *b1 = r.targetMidi[0];
    *upperDelta = 0;
    for (v = 1; v < r.nVoices; ++v)
        *upperDelta += r.targetMidi[v] - a[v];
}

static void test_h25_choir_motion_continuous(void)
{
    int b0, b1, up0, up50, up100;

    printf("H25 - Stufenloses Choir Motion 0/50/100 %%\n");

    h25_measure(0.0f, 0, &b0, &b1, &up0);
    CHECK(b1 == b0);            /* Bass bleibt */
    CHECK(up0 == 0);            /* nichts bewegt sich */

    h25_measure(50.0f, 0, &b0, &b1, &up50);
    CHECK(b1 == b0);            /* Bass verankert */
    CHECK(up50 > 0);            /* Oberstimmen steigen */

    h25_measure(100.0f, 0, &b0, &b1, &up100);
    CHECK(up100 > up50);        /* staerkeres Mitwandern */
    CHECK(b1 >= 31 && b1 <= 50);
    CHECK(abs(b1 - b0) <= 12);  /* Bass wandert hoechstens eine Oktave */

    /* explicitBass: Bass bleibt auf dem Akkordgrundton. */
    h25_measure(100.0f, 1, &b0, &b1, &up100);
    CHECK(pc_of(b1) == 0);
    CHECK(b1 >= 31 && b1 <= 50);
}

static void test_h26_dual_bass_spacing(void)
{
    static const int octaveKeys[8] = { 7, 8, 9, 10, 11, 0, 1, 2 };
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int key, k, muddy = 0;
    int octaveOk = 1, unisonOk = 1, pcOk = 1, rangeOk = 1;

    printf("H26 - Dual-Bass-Abstand (Big Choir 8v, alle 12 Tonarten)\n");

    for (key = 0; key < 12; ++key) {
        uint16_t m = (uint16_t)((1u << key) | (1u << ((key + 4) % 12))
                                | (1u << ((key + 7) % 12)));
        int b1, b2, gap, isOctaveKey = 0;
        memset(&cfg, 0, sizeof(cfg));
        cfg.gridMask = m;
        cfg.rootPc = key;
        cfg.bassPc = key;
        cfg.isChordGrid = 1;
        cfg.voicing = PL_HVOICE_BIG_CHOIR_8V;
        cfg.snapPct = 100.0f;
        cfg.chordQuality = PL_CHORD_MAJ;
        cfg.explicitBass = 1;
        cfg.maxVoices = PL_MAX_VOICES;
        pl_harmony_init(&st);
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 100.0f, 1, &r);
        b1 = r.targetMidi[0];
        b2 = r.targetMidi[1];
        gap = b2 - b1;
        if (pc_of(b1) != key || pc_of(b2) != key)
            pcOk = 0;
        if (b1 < 31 || b1 > 50 || b2 < 31 || b2 > 50)
            rangeOk = 0;
        if (gap != 0 && gap != 12)
            muddy = 1;
        for (k = 0; k < 8; ++k)
            if (octaveKeys[k] == key)
                isOctaveKey = 1;
        if (isOctaveKey && gap != 12)
            octaveOk = 0;
        if (!isOctaveKey && gap != 0)
            unisonOk = 0;
        printf("  (key %2d: Bass1 %d, Bass2 %d, gap %d)\n", key, b1, b2, gap);
    }
    CHECK(pcOk);
    CHECK(rangeOk);
    CHECK(muddy == 0);
    CHECK(octaveOk);
    CHECK(unisonOk);
}

static void test_h27_rt_guard(void)
{
    enum { BLK = 256 };
    static float inR[BLK];
    PL_Instance* s;
    PL_ParamBlock b;
    float in[BLK], o0[BLK], o1[BLK];
    const float* ip[2];
    float* op[2];
    PL_MidiInEvent ev[8] = {0};

    double phase = 0.0;
    int src, i, block, viol;

    printf("H27 - RT-Guard: keine Allokation/Locks im Harmony-Pfad\n");

    ip[0] = in;
    ip[1] = inR;
    op[0] = o0;
    op[1] = o1;

    for (src = 4; src <= 5; ++src) {
        for (i = 0; i < PL_PARAM_COUNT; ++i) {
            const PL_ParamDesc* d = pl_params_at(i);
            b.value[i] = (d != NULL) ? (float)d->def : 0.0f;
        }
        b.generation = 0;
        b.value[PL_PARAM_PITCH_SOURCE] = (float)src;
        b.value[PL_PARAM_HARMONY_KEY] = 0.0f;
        b.value[PL_PARAM_HARMONY_SCALE] = 0.0f;
        b.value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_GOSPEL_SATB;
        b.value[PL_PARAM_HARMONY_TRACK] = 100.0f;
        b.value[PL_PARAM_HARMONY_MOTION] = 50.0f;
        b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 1.0f;
        b.value[PL_PARAM_GLIDE_MS] = 80.0f;
        b.value[PL_PARAM_PORTAMENTO_MODE] = (float)PL_PORTAMENTO_LEGATO;
        b.value[PL_PARAM_MAX_VOICES] = 8.0f;
        b.value[PL_PARAM_A4] = 440.0f;

        s = pl_instance_create();
        CHECK(s != NULL);
        if (s == NULL)
            continue;
        CHECK(pl_instance_prepare(s, 48000, BLK, 2, 2, &b) == 0);

        memset(ev, 0, sizeof(ev));
        for (i = 0; i < 3; ++i) {
            ev[i].type = PL_MIDIIN_NOTE_ON;
            ev[i].channel = 1;
            ev[i].note = (i == 0) ? 60 : (i == 1 ? 64 : 67);
            ev[i].velocity = 100;
        }

        pl_rt_guard_reset();
        pl_rt_guard_enter("wp102 harmony");
        for (block = 0; block < 240; ++block) {
            const double t = (double)block * (double)BLK / 48000.0;
            const float f = 261.625565f
                * (float)(1.0 + 0.02 * sin(2.0 * 3.141592653589793 * 5.0 * t));
            h21_inst_sine(in, BLK, f, &phase);
            pl_instance_begin_block(s, &b);
            if (src == 5 && block >= 0 && block < 3)
                pl_instance_process(s, ip, op, 2, 2, BLK, &ev[block], 1,
                                    NULL, 0, NULL);
            else if (src == 5 && block == 60) {
                PL_MidiInEvent off[3] = {0};

                memset(off, 0, sizeof(off));
                for (i = 0; i < 3; ++i) {
                    off[i].type = PL_MIDIIN_NOTE_OFF;
                    off[i].channel = 1;
                    off[i].note = (i == 0) ? 60 : (i == 1 ? 64 : 67);
                }
                pl_instance_process(s, ip, op, 2, 2, BLK, off, 3, NULL, 0,
                                    NULL);
            } else
                pl_instance_process(s, ip, op, 2, 2, BLK, NULL, 0, NULL, 0,
                                    NULL);
        }
        pl_rt_guard_exit();
        viol = pl_rt_guard_violation_count();
        printf("  (src=%d: %d Verstoesse, Mechanismus %s)\n", src, viol,
               pl_rt_guard_mechanism_name());
        CHECK(viol == 0);
        pl_instance_destroy(&s);
    }
}

/* ------------------------------------------------------------------ */
/* H28 - WP-102: Chord Hold = Off Re-Entry auf demselben Gesangston    */
/* ------------------------------------------------------------------ */

static void test_h28_chord_hold_off_reentry(void)
{
    enum { BLK = 256 };
    const uint16_t cTriad = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
    PL_HarmonyState st;
    PL_HarmonyConfig cfg;
    PL_HarmonyResult r;
    int i;

    printf("H28 - Chord Hold = Off: Wiedereinstieg auf demselben Gesangston\n");

    /* 1) Modul-Ebene: nach genulltem Resultat (Chord-Pause) muss derselbe
     *    Akkord auf demselben stabilen C4 sofort wieder Stimmen liefern. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = cTriad;
    cfg.rootPc = 0;
    cfg.bassPc = 0;
    cfg.isChordGrid = 1;
    cfg.voicing = PL_HVOICE_GOSPEL_SATB;
    cfg.snapPct = 100.0f;
    cfg.motionPct = 50.0f;
    cfg.maxVoices = PL_MAX_VOICES;

    pl_harmony_init(&st);
    memset(&r, 0, sizeof(r));
    for (i = 0; i < 15; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 5.33f, 1, &r);
    CHECK(r.nVoices == 4);

    /* Akkord losgelassen -> pl_instance nullt lastHarmony und meldet Gap. */
    memset(&r, 0, sizeof(r));
    for (i = 0; i < 20; ++i)
        pl_harmony_notify_chord_gap(&st, 5.33f, PL_PORTAMENTO_LEGATO);

    /* Derselbe Akkord erneut gegriffen, Gesang bleibt unveraendert auf C4. */
    pl_harmony_resolve_ex(&st, 60.0f, &cfg, 5.33f, 1, &r);
    CHECK(r.nVoices == 4);

    /* 2) End-to-End ueber pl_instance mit Chord Hold = Off. */
    {
        PL_Instance* s;
        PL_ParamBlock b;
        PL_UiState ui;
        PL_MidiInEvent onC[3] = {0}, offC[3] = {0}, onF[3] = {0};

        static float in[BLK], inR[BLK], o0[BLK], o1[BLK];
        const float* ip[2];
        float* op[2];
        double phase = 0.0;
        int block;

        ip[0] = in; ip[1] = inR;
        op[0] = o0; op[1] = o1;
        memset(inR, 0, sizeof(inR));

        for (i = 0; i < PL_PARAM_COUNT; ++i) {
            const PL_ParamDesc* d = pl_params_at(i);
            b.value[i] = (d != NULL) ? (float)d->def : 0.0f;
        }
        b.generation = 0;
        b.value[PL_PARAM_PITCH_SOURCE] = 5.0f;                 /* MIDI Chord */
        b.value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_GOSPEL_SATB;
        b.value[PL_PARAM_HARMONY_TRACK] = 100.0f;
        b.value[PL_PARAM_HARMONY_MOTION] = 50.0f;
        b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 0.0f;           /* Hold = Off */
        b.value[PL_PARAM_MAX_VOICES] = 8.0f;
        b.value[PL_PARAM_A4] = 440.0f;

        memset(onC, 0, sizeof(onC));
        memset(offC, 0, sizeof(offC));
        memset(onF, 0, sizeof(onF));
        for (i = 0; i < 3; ++i) {
            onC[i].type = PL_MIDIIN_NOTE_ON;
            onC[i].channel = 1;
            onC[i].note = (i == 0) ? 60 : (i == 1 ? 64 : 67);
            onC[i].velocity = 100;
            offC[i].type = PL_MIDIIN_NOTE_OFF;
            offC[i].channel = 1;
            offC[i].note = onC[i].note;
            onF[i].type = PL_MIDIIN_NOTE_ON;
            onF[i].channel = 1;
            onF[i].note = (i == 0) ? 53 : (i == 1 ? 57 : 60);
            onF[i].velocity = 100;
        }

        s = pl_instance_create();
        CHECK(s != NULL);
        if (s != NULL) {
            CHECK(pl_instance_prepare(s, 48000, BLK, 2, 2, &b) == 0);

            /* Warmup auf C4, dann C-E-G druecken. */
            for (block = 0; block < 40; ++block) {
                h21_inst_sine(in, BLK, 261.625565f, &phase);
                pl_instance_begin_block(s, &b);
                pl_instance_process(s, ip, op, 2, 2, BLK,
                                    (block == 10) ? onC : NULL,
                                    (block == 10) ? 3 : 0, NULL, 0, NULL);
            }
            pl_instance_get_ui(s, &ui);
            CHECK(ui.chordRootPc == 0);
            CHECK(ui.activeVoices >= 4);

            /* Tasten loslassen, C4 durchgehend weiter singen (> 40 ms Hold). */
            for (block = 0; block < 45; ++block) {
                h21_inst_sine(in, BLK, 261.625565f, &phase);
                pl_instance_begin_block(s, &b);
                pl_instance_process(s, ip, op, 2, 2, BLK,
                                    (block == 0) ? offC : NULL,
                                    (block == 0) ? 3 : 0, NULL, 0, NULL);
            }
            pl_instance_get_ui(s, &ui);
            CHECK(ui.chordRootPc == -1);
            CHECK(ui.activeVoices == 0);

            /* C-E-G erneut greifen, weiter exakt C4 singen -> Stimmen starten! */
            for (block = 0; block < 30; ++block) {
                h21_inst_sine(in, BLK, 261.625565f, &phase);
                pl_instance_begin_block(s, &b);
                pl_instance_process(s, ip, op, 2, 2, BLK,
                                    (block == 0) ? onC : NULL,
                                    (block == 0) ? 3 : 0, NULL, 0, NULL);
            }
            pl_instance_get_ui(s, &ui);
            CHECK(ui.chordRootPc == 0);
            CHECK(ui.activeVoices >= 4);

            /* Nochmal loslassen, dann F-A-C auf demselben C4 greifen. */
            for (block = 0; block < 45; ++block) {
                h21_inst_sine(in, BLK, 261.625565f, &phase);
                pl_instance_begin_block(s, &b);
                pl_instance_process(s, ip, op, 2, 2, BLK,
                                    (block == 0) ? offC : NULL,
                                    (block == 0) ? 3 : 0, NULL, 0, NULL);
            }
            for (block = 0; block < 30; ++block) {
                h21_inst_sine(in, BLK, 261.625565f, &phase);
                pl_instance_begin_block(s, &b);
                pl_instance_process(s, ip, op, 2, 2, BLK,
                                    (block == 0) ? onF : NULL,
                                    (block == 0) ? 3 : 0, NULL, 0, NULL);
            }
            pl_instance_get_ui(s, &ui);
            CHECK(ui.chordRootPc == 5);
            CHECK(ui.activeVoices >= 4);

            pl_instance_destroy(&s);
        }
    }
}

/* ------------------------------------------------------------------ */
/* H29 - WP-116: 16-Stimmen Custom Choir, Rollen-Panning & Budget      */
/* ------------------------------------------------------------------ */

static void test_h29_custom_choir_16(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    PL_HarmonyState st;
    PL_HarmonyResult r;
    int v;

    printf("H29 - WP-116: 16-Stimmen Custom Choir, Rollen-Panning & Budget\n");

    /* 1) 5 Tenors + 1 Bass (maxVoices = 6). */
    {
        const uint8_t slots[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
            PL_HSLOT_BASS, PL_HSLOT_TENOR, PL_HSLOT_TENOR, PL_HSLOT_TENOR,
            PL_HSLOT_TENOR, PL_HSLOT_TENOR, PL_HSLOT_OFF, PL_HSLOT_OFF,
            PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
            PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF
        };
        int nBass = 0, nTenor = 0, nCenter = 0, n055 = 0, n100 = 0;
        float sum = 0.0f;

        pl_harmony_init(&st);
        resolve_cfg_voices(&st, 60.0f, cMajor, 0, -1,
                           PL_HVOICE_CUSTOM_CHOIR, 0, 100.0f, 0.0f, 0,
                           slots, 6, 100.0f, &r);
        CHECK(r.nVoices == 6);
        for (v = 0; v < r.nVoices; ++v) {
            sum += r.pan[v];
            if (r.role[v] == PL_HROLE_BASS) {
                ++nBass;
                CHECK(fabsf(r.pan[v]) < 1e-6f);
            } else if (r.role[v] == PL_HROLE_TENOR) {
                const float ap = fabsf(r.pan[v]);
                ++nTenor;
                if (ap < 1e-4f)
                    ++nCenter;
                else if (close_enough((double)ap, 0.55, 1e-4))
                    ++n055;
                else if (close_enough((double)ap, 1.0, 1e-4))
                    ++n100;
                else
                    CHECK(0);
            } else {
                CHECK(0);
            }
        }
        CHECK(nBass == 1);
        CHECK(nTenor == 5);
        CHECK(nCenter == 1);
        CHECK(n055 == 2);
        CHECK(n100 == 2);
        CHECK(fabs((double)sum) < 1e-4);
    }

    /* 2) 3x Follow +5th (maxVoices = 8): -0.90, +0.90, 0.0. */
    {
        const uint8_t slots[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
            PL_HSLOT_FOLLOW_HIGH_5TH, PL_HSLOT_FOLLOW_HIGH_5TH,
            PL_HSLOT_FOLLOW_HIGH_5TH, PL_HSLOT_OFF, PL_HSLOT_OFF,
            PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
            PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF,
            PL_HSLOT_OFF, PL_HSLOT_OFF, PL_HSLOT_OFF
        };
        float sum = 0.0f;

        pl_harmony_init(&st);
        resolve_cfg_voices(&st, 60.0f, cMajor, 0, -1,
                           PL_HVOICE_CUSTOM_CHOIR, 0, 100.0f, 0.0f, 0,
                           slots, 8, 100.0f, &r);
        CHECK(r.nVoices == 3);
        for (v = 0; v < r.nVoices; ++v) {
            CHECK(r.role[v] == PL_HROLE_HIGH_5TH);
            sum += r.pan[v];
        }
        CHECK(close_enough((double)r.pan[0], -0.90, 1e-4));
        CHECK(close_enough((double)r.pan[1],  0.90, 1e-4));
        CHECK(fabs((double)r.pan[2]) < 1e-6);
        CHECK(fabs((double)sum) < 1e-4);
    }

    /* 3) Full 16-voice Custom Choir and budget reduction/recovery. */
    {
        const uint8_t slots[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
            PL_HSLOT_BASS, PL_HSLOT_BASS,
            PL_HSLOT_BARITONE, PL_HSLOT_BARITONE,
            PL_HSLOT_TENOR, PL_HSLOT_TENOR, PL_HSLOT_TENOR,
            PL_HSLOT_ALTO, PL_HSLOT_ALTO, PL_HSLOT_ALTO,
            PL_HSLOT_SOPRANO, PL_HSLOT_SOPRANO, PL_HSLOT_SOPRANO,
            PL_HSLOT_FOLLOW_LOW_3RD, PL_HSLOT_FOLLOW_HIGH_3RD,
            PL_HSLOT_FOLLOW_HIGH_5TH
        };
        int noteOk = 1, finiteOk = 1;
        float sum = 0.0f, bassMax = 0.0f;

        pl_harmony_init(&st);
        resolve_cfg_voices(&st, 60.0f, cMajor, 0, -1,
                           PL_HVOICE_CUSTOM_CHOIR, 0, 100.0f, 0.0f, 0,
                           slots, 16, 100.0f, &r);
        CHECK(r.nVoices == 16);
        for (v = 0; v < r.nVoices; ++v) {
            sum += r.pan[v];
            if (r.targetMidi[v] < 12 || r.targetMidi[v] > 108)
                noteOk = 0;
            if (!isfinite(r.factor[v]))
                finiteOk = 0;
            if (r.role[v] == PL_HROLE_BASS
                && fabsf(r.pan[v]) > bassMax)
                bassMax = fabsf(r.pan[v]);
        }
        CHECK(noteOk);
        CHECK(finiteOk);
        CHECK(fabs((double)sum) < 1e-4);
        CHECK(bassMax <= 0.16f);

        /* Budget reduction to 6 voices: clean truncation, pan sum stays 0. */
        pl_harmony_init(&st);
        resolve_cfg_voices(&st, 60.0f, cMajor, 0, -1,
                           PL_HVOICE_CUSTOM_CHOIR, 0, 100.0f, 0.0f, 0,
                           slots, 6, 100.0f, &r);
        CHECK(r.nVoices == 6);
        sum = 0.0f;
        for (v = 0; v < r.nVoices; ++v)
            sum += r.pan[v];
        CHECK(fabs((double)sum) < 1e-4);

        /* Raising Max Voices back to 16 restores all 16 voices. */
        pl_harmony_init(&st);
        resolve_cfg_voices(&st, 60.0f, cMajor, 0, -1,
                           PL_HVOICE_CUSTOM_CHOIR, 0, 100.0f, 0.0f, 0,
                           slots, 16, 100.0f, &r);
        CHECK(r.nVoices == 16);
        sum = 0.0f;
        for (v = 0; v < r.nVoices; ++v)
            sum += r.pan[v];
        CHECK(fabs((double)sum) < 1e-4);
    }
}

/* ------------------------------------------------------------------ */
/* WP-117 H30-H34: Direct Scale Tracking & Attack-Overshoot-Fix       */
/* ------------------------------------------------------------------ */

static void wp117_scale_cfg(PL_HarmonyConfig* cfg, uint16_t mask, int root,
                            PL_HarmonyVoicing voicing, float snap)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->gridMask = mask;
    cfg->rootPc = root;
    cfg->bassPc = -1;
    cfg->isChordGrid = 0;
    cfg->voicing = voicing;
    cfg->snapPct = snap;
    cfg->portamentoMode = PL_PORTAMENTO_OFF;
    cfg->maxVoices = PL_MAX_VOICES;
}

static double wp117_interval_semis(float factor)
{
    return 12.0 * log((double)factor) / log(2.0);
}

static void test_h30_scale_voronoi(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    const uint16_t dMajor = pl_harmony_scale_mask(2, PL_HSCALE_MAJOR);
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int i, v, badLock = 0, badTarget = 0;

    printf("H30 - WP-117: Direkte Skalen-Voronoi-Zonen\n");

    /* 1) Classic 3rd Above: +60/+85 ct ueber C bleiben auf C4 (Ziel E4),
     *    D4+60 ct -> F4, F4+60 ct -> A4; nie C#/D#/F#. */
    wp117_scale_cfg(&cfg, cMajor, 0, PL_HVOICE_THIRD_ABOVE, 100.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 60; ++i) {
        pl_harmony_resolve_ex(&st, 60.60f, &cfg, 2.67f, 1, &r);
        if (st.lockedMidi >= 0
            && !(cMajor & (uint16_t)(1u << pc_of(st.lockedMidi))))
            badLock = 1;
    }
    CHECK(st.lockedMidi == 60);
    CHECK(r.targetMidi[0] == 64);
    for (i = 0; i < 60; ++i) {
        pl_harmony_resolve_ex(&st, 60.85f, &cfg, 2.67f, 1, &r);
        if (st.lockedMidi >= 0
            && !(cMajor & (uint16_t)(1u << pc_of(st.lockedMidi))))
            badLock = 1;
    }
    CHECK(st.lockedMidi == 60);
    CHECK(r.targetMidi[0] == 64);
    for (i = 0; i < 80; ++i)
        pl_harmony_resolve_ex(&st, 62.60f, &cfg, 2.67f, 1, &r);
    CHECK(st.lockedMidi == 62);
    CHECK(r.targetMidi[0] == 65);
    for (i = 0; i < 80; ++i)
        pl_harmony_resolve_ex(&st, 65.60f, &cfg, 2.67f, 1, &r);
    CHECK(st.lockedMidi == 65);
    CHECK(r.targetMidi[0] == 69);
    CHECK(badLock == 0);

    /* 2) SATB Choir: Anker bleibt auf gueltigen Skalenstufen. */
    wp117_scale_cfg(&cfg, cMajor, 0, PL_HVOICE_SATB_CHOIR, 100.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 120; ++i)
        pl_harmony_resolve_ex(&st, 60.60f, &cfg, 2.67f, 1, &r);
    CHECK(st.choirAnchorNote == 60);
    for (i = 0; i < 120; ++i)
        pl_harmony_resolve_ex(&st, 60.85f, &cfg, 2.67f, 1, &r);
    CHECK(st.choirAnchorNote == 60);
    for (i = 0; i < 160; ++i)
        pl_harmony_resolve_ex(&st, 62.60f, &cfg, 2.67f, 1, &r);
    CHECK(st.choirAnchorNote == 62);
    for (i = 0; i < 160; ++i)
        pl_harmony_resolve_ex(&st, 65.60f, &cfg, 2.67f, 1, &r);
    CHECK(st.choirAnchorNote == 65);
    for (v = 0; v < r.nVoices; ++v) {
        if (!(cMajor & (uint16_t)(1u << pc_of(r.targetMidi[v]))))
            badTarget = 1;
    }
    CHECK(badTarget == 0);

    /* 3) Live-Tonartenwechsel C-Dur -> D-Dur, waehrend C4 gerastet ist. */
    wp117_scale_cfg(&cfg, cMajor, 0, PL_HVOICE_THIRD_ABOVE, 100.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 60; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 1, &r);
    CHECK(st.lockedMidi == 60);
    cfg.gridMask = dMajor;
    cfg.rootPc = 2;
    badLock = 0;
    badTarget = 0;
    for (i = 0; i < 120; ++i) {
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 1, &r);
        if (st.lockedMidi < 0
            || !(dMajor & (uint16_t)(1u << pc_of(st.lockedMidi))))
            badLock = 1;
        for (v = 0; v < r.nVoices; ++v) {
            if (!(dMajor & (uint16_t)(1u << pc_of(r.targetMidi[v]))))
                badTarget = 1;
        }
    }
    CHECK(st.initialized == 1);
    CHECK(badLock == 0);
    CHECK(badTarget == 0);

    /* Choir: derselbe Live-Wechsel. */
    wp117_scale_cfg(&cfg, cMajor, 0, PL_HVOICE_SATB_CHOIR, 100.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 120; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 1, &r);
    CHECK(st.choirAnchorNote == 60);
    cfg.gridMask = dMajor;
    cfg.rootPc = 2;
    badLock = 0;
    badTarget = 0;
    for (i = 0; i < 160; ++i) {
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 1, &r);
        if (st.choirAnchorNote < 0
            || !(dMajor & (uint16_t)(1u << pc_of(st.choirAnchorNote))))
            badLock = 1;
        for (v = 0; v < r.nVoices; ++v) {
            if (!(dMajor & (uint16_t)(1u << pc_of(r.targetMidi[v]))))
                badTarget = 1;
        }
    }
    CHECK(badLock == 0);
    CHECK(badTarget == 0);
}

static void h31_attack_case(PL_HarmonyVoicing voicing, int checkTarget)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    const float dtMs = 2.67f;
    int i, hitHigher = 0;

    wp117_scale_cfg(&cfg, cMajor, 0, voicing, 100.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 38; ++i)          /* ~101 ms Silbenpause */
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 0, &r);
    for (i = 0; i < 22; ++i) {
        const float t = (float)i * dtMs;
        float m = 61.35f - 0.025f * t;   /* -2.5 ct/ms */
        if (m < 60.0f)
            m = 60.0f;
        pl_harmony_resolve_ex(&st, m, &cfg, dtMs, 1, &r);
        if (voicing >= PL_HVOICE_SATB_CHOIR) {
            if (st.choirAnchorNote == 62)
                hitHigher = 1;
        } else if (st.lockedMidi == 62) {
            hitHigher = 1;
        }
    }
    for (i = 0; i < 60; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 1, &r);
    CHECK(hitHigher == 0);
    if (voicing >= PL_HVOICE_SATB_CHOIR) {
        CHECK(st.choirAnchorNote == 60);
    } else {
        CHECK(st.lockedMidi == 60);
        if (checkTarget)
            CHECK(r.targetMidi[0] == 64);
    }
}

static float h31_slide_commit_ms(PL_HarmonyVoicing voicing)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    const float dtMs = 2.67f;
    float commitMs = -1.0f;
    int i;

    wp117_scale_cfg(&cfg, cMajor, 0, voicing, 100.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 38; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 0, &r);
    for (i = 0; i < 46; ++i) {       /* ~123 ms gleitende Phase */
        const float t = (float)i * dtMs;
        int done;
        pl_harmony_resolve_ex(&st, 60.0f + 0.01f * t, &cfg, dtMs, 1, &r);
        if (voicing >= PL_HVOICE_SATB_CHOIR)
            done = st.choirAnchorInit ? 1 : 0;
        else
            done = (st.initialized && !st.onsetPending
                    && st.lockedMidi >= 0) ? 1 : 0;
        if (done && commitMs < 0.0f)
            commitMs = t;
    }
    return commitMs;
}

static void test_h31_slope_gate(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    const float dtMs = 2.67f;
    float commitMs;
    int i, upwardLock = 0;

    printf("H31 - WP-117: Attack-Overshoot Slope Gate (df0/dt)\n");

    h31_attack_case(PL_HVOICE_THIRD_ABOVE, 1);
    h31_attack_case(PL_HVOICE_SATB_CHOIR, 0);

    /* 55-ms-Hartkappe: langsamer 120-ms-Slide darf nicht hungern. */
    commitMs = h31_slide_commit_ms(PL_HVOICE_THIRD_ABOVE);
    printf("  (Slide Classic commit %.1f ms)\n", (double)commitMs);
    CHECK(commitMs > 0.0f && commitMs <= 60.5f);
    commitMs = h31_slide_commit_ms(PL_HVOICE_SATB_CHOIR);
    printf("  (Slide SATB commit %.1f ms)\n", (double)commitMs);
    CHECK(commitMs > 0.0f && commitMs <= 60.5f);

    /* Ruhiger Legato-Fall D4 (-2 ct/ms) ueber 61.4 darf nicht auf D4
     * hochrasten (Richtungs-Veto), waehrend der Aufwaertsschritt
     * C4 -> D4 normal in <= 35 ms committet. */
    wp117_scale_cfg(&cfg, cMajor, 0, PL_HVOICE_THIRD_ABOVE, 100.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 100; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 1, &r);
    CHECK(st.lockedMidi == 60);
    for (i = 0; i < 45; ++i) {
        const float t = (float)i * dtMs;
        float m = 62.0f - 0.02f * t;
        if (m < 60.0f)
            m = 60.0f;
        pl_harmony_resolve_ex(&st, m, &cfg, dtMs, 1, &r);
        if (st.lockedMidi > 60)
            upwardLock = 1;
    }
    for (i = 0; i < 30; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 1, &r);
    CHECK(upwardLock == 0);
    CHECK(st.lockedMidi == 60);

    pl_harmony_init(&st);
    for (i = 0; i < 100; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 1, &r);
    commitMs = -1.0f;
    for (i = 0; i < 30; ++i) {
        pl_harmony_resolve_ex(&st, 62.0f, &cfg, dtMs, 1, &r);
        if (st.lockedMidi == 62 && commitMs < 0.0f)
            commitMs = (float)(i + 1) * dtMs;
    }
    printf("  (Up-Step C4->D4 commit %.1f ms)\n", (double)commitMs);
    CHECK(commitMs > 0.0f && commitMs <= 35.5f);
    CHECK(st.lockedMidi == 62);
}

static void test_h32_relative_interval(void)
{
    const uint16_t cMajor = mask_bits(0, 2, 4, 5, 7, 9, 11);
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    const float dtMs = 2.67f;
    const double pi = 3.141592653589793;
    double prev, cur, maxJump = 0.0, at150 = 0.0, maxErrCt = 0.0;
    double minOut;
    int i;

    printf("H32 - WP-117: Kontinuierliches relatives Intervall-Tracking\n");

    /* C4 (+4 st) -> D4 (+3 st) legato, Portamento Off, Glide 0, Snap 0 %. */
    wp117_scale_cfg(&cfg, cMajor, 0, PL_HVOICE_THIRD_ABOVE, 0.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 300; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 1, &r);
    prev = wp117_interval_semis(r.factor[0]);
    for (i = 0; i < 500; ++i) {
        pl_harmony_resolve_ex(&st, 62.0f, &cfg, dtMs, 1, &r);
        cur = wp117_interval_semis(r.factor[0]);
        if (fabs(cur - prev) > maxJump)
            maxJump = fabs(cur - prev);
        prev = cur;
        if (i == 56)
            at150 = cur;
    }
    printf("  (Snap 0: max jump %.1f ct, after 150 ms %.3f st)\n",
           maxJump * 100.0, at150);
    CHECK(maxJump <= 0.25);                  /* <= 25 Cent pro Block */
    CHECK(at150 >= 2.95 && at150 <= 3.05);   /* nach 150 ms auf +3 st */
    CHECK(fabs(prev - 3.0) < 0.05);

    /* Vibrato +-35 ct @ 6 Hz: Intervall bleibt < 1 ct genau. */
    for (i = 0; i < 600; ++i) {
        const double t = (double)i * (double)dtMs * 0.001;
        const float m = 62.0f
            + 0.35f * (float)sin(2.0 * pi * 6.0 * t);
        double err;
        pl_harmony_resolve_ex(&st, m, &cfg, dtMs, 1, &r);
        err = fabs(wp117_interval_semis(r.factor[0]) - 3.0) * 100.0;
        if (err > maxErrCt)
            maxErrCt = err;
    }
    printf("  (Vibrato interval error max %.3f ct)\n", maxErrCt);
    CHECK(maxErrCt < 1.0);

    /* Pitch Snap = 100 %: identischer Uebergang bleibt exakt quantisiert. */
    wp117_scale_cfg(&cfg, cMajor, 0, PL_HVOICE_THIRD_ABOVE, 100.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 300; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 1, &r);
    for (i = 0; i < 300; ++i)
        pl_harmony_resolve_ex(&st, 62.0f, &cfg, dtMs, 1, &r);
    CHECK(r.targetMidi[0] == 65);
    CHECK(fabs(wp117_interval_semis(r.factor[0])
               - ((double)r.targetMidi[0] - 62.0)) < 1.0e-3);

    /* Frische Phrase nach 100 ms Pause: C4 -> G4 bei Snap 0 %. Waehrend
     * der 24-ms-Onset-Entprellung darf der Ausgang nicht auf das alte
     * C4-Phrasenziel (64.0) zurueckfallen, sondern folgt sofort im alten
     * Intervall (+4 st) -> mindestens 69.0. */
    wp117_scale_cfg(&cfg, cMajor, 0, PL_HVOICE_THIRD_ABOVE, 0.0f);
    pl_harmony_init(&st);
    for (i = 0; i < 100; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 1, &r);
    for (i = 0; i < 40; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, dtMs, 0, &r);
    CHECK(st.onsetPending == 1);
    minOut = 1.0e9;
    for (i = 0; i < 30; ++i) {
        double o;
        pl_harmony_resolve_ex(&st, 67.0f, &cfg, dtMs, 1, &r);
        o = 67.0 + wp117_interval_semis(r.factor[0]);
        if (o < minOut)
            minOut = o;
    }
    CHECK(minOut >= 69.0);
}

static void test_h33_midi_chord_bit_identity(void)
{
    const uint16_t cTriad = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int i, v, committed = 0, pcOk = 1;
    double oldTarget, maxAbove = -1.0e9;

    printf("H33 - WP-117: MIDI-Chord-Bit-Identitaet\n");

    memset(&cfg, 0, sizeof(cfg));
    cfg.gridMask = cTriad;
    cfg.rootPc = 0;
    cfg.bassPc = 0;
    cfg.isChordGrid = 1;
    cfg.voicing = PL_HVOICE_THIRD_ABOVE;
    cfg.snapPct = 100.0f;
    cfg.portamentoMode = PL_PORTAMENTO_OFF;
    cfg.maxVoices = PL_MAX_VOICES;

    /* Chromatische Hysterese +-0.65 im Chord-Modus unveraendert. */
    pl_harmony_init(&st);
    pl_harmony_resolve_ex(&st, 60.0f, &cfg, 100.0f, 1, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_ex(&st, 60.60f, &cfg, 100.0f, 1, &r);
    CHECK(st.lockedMidi == 60);
    pl_harmony_resolve_ex(&st, 60.66f, &cfg, 100.0f, 1, &r);
    CHECK(st.lockedMidi == 61);
    CHECK(r.targetMidi[0] == 64);

    /* +-1-HT-Klemme bleibt aktiv (wie H20 Teil 4). */
    cfg.voicing = PL_HVOICE_THIRD_BELOW;
    cfg.snapPct = 50.0f;
    pl_harmony_init(&st);
    for (i = 0; i < 200; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 1, &r);
    oldTarget = (double)r.targetMidi[0];
    for (i = 0; i < 200; ++i) {
        pl_harmony_resolve_ex(&st, 67.0f, &cfg, 2.67f, 1, &r);
        if (st.lockedMidi == 60) {
            const double o = out_pitch_midi(67.0f, r.factor[0]);
            if (o - oldTarget > maxAbove)
                maxAbove = o - oldTarget;
        } else {
            committed = 1;
        }
    }
    CHECK(committed == 1);
    CHECK(maxAbove > 0.05 && maxAbove <= 1.05);

    /* SATB Choir im Chord-Modus bleibt chromatisch: C4 -> C#4 (61.0)
     * verschiebt den Anker (im Scale-Modus wuerde C4s Voronoi-Zone halten). */
    cfg.voicing = PL_HVOICE_SATB_CHOIR;
    cfg.snapPct = 100.0f;
    pl_harmony_init(&st);
    for (i = 0; i < 120; ++i)
        pl_harmony_resolve_ex(&st, 60.0f, &cfg, 2.67f, 1, &r);
    CHECK(st.choirAnchorNote == 60);
    for (i = 0; i < 260; ++i)
        pl_harmony_resolve_ex(&st, 61.0f, &cfg, 2.67f, 1, &r);
    CHECK(st.choirAnchorNote == 61);
    for (v = 0; v < r.nVoices; ++v) {
        if (!(cTriad & (uint16_t)(1u << pc_of(r.targetMidi[v]))))
            pcOk = 0;
    }
    CHECK(pcOk == 1);
}

static void test_h34_stress_guard(void)
{
    const uint16_t masks[3] = {
        mask_bits(0, 2, 4, 5, 7, 9, 11),
        (uint16_t)0,
        (uint16_t)((1u << 0) | (1u << 4) | (1u << 7))
    };
    const float inputs[4] = { NAN, INFINITY, -20.0f, 140.0f };
    const float dts[3] = { 2.67f, 0.0f, -5.0f };
    const PL_HarmonyVoicing voicings[2] = {
        PL_HVOICE_THIRD_ABOVE, PL_HVOICE_SATB_CHOIR
    };
    PL_HarmonyState st;
    PL_HarmonyResult r;
    PL_HarmonyConfig cfg;
    int vi, mi, ii, di, v, ok = 1, viol;

    printf("H34 - WP-117: NaN/Inf, Extremtonhoehen, leere Maske & RT-Guard\n");

    pl_rt_guard_reset();
    pl_rt_guard_enter("wp117 stress");
    for (vi = 0; vi < 2; ++vi) {
        memset(&cfg, 0, sizeof(cfg));
        cfg.rootPc = 0;
        cfg.bassPc = -1;
        cfg.isChordGrid = 0;
        cfg.voicing = voicings[vi];
        cfg.snapPct = 50.0f;
        cfg.portamentoMode = PL_PORTAMENTO_OFF;
        cfg.maxVoices = PL_MAX_VOICES;
        for (mi = 0; mi < 3; ++mi) {
            cfg.gridMask = masks[mi];
            for (ii = 0; ii < 4; ++ii) {
                for (di = 0; di < 3; ++di) {
                    pl_harmony_init(&st);
                    pl_harmony_resolve_ex(&st, inputs[ii], &cfg, dts[di], 1,
                                          &r);
                    for (v = 0; v < r.nVoices; ++v) {
                        if (!isfinite(r.factor[v])
                            || r.factor[v] < 0.125f
                            || r.factor[v] > 16.0f)
                            ok = 0;
                        if (r.targetMidi[v] < 12 || r.targetMidi[v] > 108)
                            ok = 0;
                    }
                }
            }
        }
    }
    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();
    CHECK(ok == 1);
    CHECK(viol == 0);
    printf("  (%d RT-Verstoesse, Mechanismus %s)\n", viol,
           pl_rt_guard_mechanism_name());
}

int main(void)
{
    printf("harmony_test: Start\n");
    test_h1_scales();
    test_h2_stepping();
    test_h3_hysteresis();
    test_h4_tracking();
    test_h5_edges();
    test_h6_onset_overshoot();
    test_h7_note_transition();
    test_h8_glitch_rejection();
    test_h9_register_bass();
    test_h10_three_tenors();
    test_h11_avoid_lead();
    test_h12_custom_choir();
    test_h13_snap_pull();
    test_h14_big_choir_pan();
    test_h15_scale_implied_triad();
    test_h16_zero_spike();
    test_h17_octave_range();
    test_h18_choir_motion();
    test_h19_choir_melody_dip();
    test_h20_wp91_scale_glide();
    test_h21_wp92b_harmony_portamento();
    test_h22_scale_onset_no_spike();
    test_h23_gospel_progression();
    test_h24_vibrato_immunity();
    test_h25_choir_motion_continuous();
    test_h26_dual_bass_spacing();
    test_h27_rt_guard();
    test_h28_chord_hold_off_reentry();
    test_h29_custom_choir_16();
    test_h30_scale_voronoi();
    test_h31_slope_gate();
    test_h32_relative_interval();
    test_h33_midi_chord_bit_identity();
    test_h34_stress_guard();

    if (g_failures == 0) {
        printf("harmony_test: PASS\n");
        return 0;
    }
    printf("harmony_test: FAIL (%d)\n", g_failures);
    return 1;
}
