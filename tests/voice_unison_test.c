/*
 * PitchLab - WP-100: Unison-Doubling & Adaptive Voice-Fill.
 *
 * Reines C11, headless. Faelle VU1..VU10:
 *   VU1  Off (1x) ist bit-identisch: eine Stimme, keine Kopien, Mono-Ceiling 1,
 *        deterministische Hashes fuer MIDI Poly/Mono/Scale/MIDI Chord.
 *   VU2  MIDI Poly 2x/3x/4x: K Stimmen, symmetrisches Panning, doppeltes
 *        Note-On verdoppelt nicht, Note-Off raeumt alle K.
 *   VU3  Clone-First-Stealing in 3x @ Max Voices 12: eine fünfte Taste stiehlt
 *        genau eine Kopie, kein Akkordton faellt; danach 4x3.
 *   VU4  Adaptives Fill: 40-ms-Debounce, Top-up nach Ueberlappung, Rebalance
 *        6+6 -> 4+4+4, keine NaN/Inf.
 *   VU5  MIDI Mono 2x/4x/Fill, Legato-Takeover aller Stimmen, klickfreie
 *        Live-Reduktion 4x -> Off.
 *   VU6  Scale/MIDI Chord: Basis-Slots 0..nBase-1 bleiben stabil, Kopien
 *        dahinter; Live-Toggle Off -> 2x -> Fill -> Off.
 *   VU7  Portamento 1:1-Akkordpaarung mit Unison (Kopien verbrauchen keine
 *        zusaetzlichen recent-Eintraege).
 *   VU8  Reconfigure-Swap (FFT 2048 -> 4096) mit Fill: alle 8 Stimmen
 *        ueberleben, keine NaN/Inf.
 *   VU9  Humanize + WP-98 Formant Spread auf Unison-Kopien.
 *   VU10 RT-Guard & Stress (Modi-Sweeps, Akkord-/Sustain-Sturm, Blockgroessen
 *        1/33/64/128/512, All-Notes-Off).
 *
 * ctest `voice_unison` (Label core).
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "pl_humanize.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_rt_guard.h"
#include "pl_voice_pool.h"

#define VU_SR        ( 48000.0 )
#define VU_BLOCK     ( 128 )
#define VU_MAX_BLOCK ( 512 )
#define VU_PI        ( 3.14159265358979323846 )
#define VU_A4        ( 69 )

static int   g_fail;
static float g_phase;
static float g_in[VU_MAX_BLOCK];
static float g_inR[VU_MAX_BLOCK];
static float g_outL[VU_MAX_BLOCK];
static float g_outR[VU_MAX_BLOCK];

static int vu_check(const char* tag, int ok, const char* detail)
{
    printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", tag,
           detail != NULL ? " : " : "", detail != NULL ? detail : "");
    if (!ok)
        ++g_fail;
    return ok;
}

static float vu_note_factor(int note)
{
    return (float)exp2(((double)note - (double)VU_A4) / 12.0);
}

/* ------------------------------------------------------------------ */
/*                       Engine-Render-Harness                        */
/* ------------------------------------------------------------------ */

static PL_PolyEngine* vu_engine(int motor, int unison, int mono, int maxV,
                                float glideMs, int portamento)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;
    pl_poly_engine_set_motor(e, motor);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_fixed_reference_note(e, VU_A4);
    pl_poly_engine_set_max_voices(e, maxV);
    pl_poly_engine_set_glide_ms(e, glideMs);
    pl_poly_engine_set_portamento_mode(e, portamento);
    pl_poly_engine_set_spread(e, 1.0f);
    pl_poly_engine_set_unison_mode(e, unison, mono);
    pl_poly_engine_prepare(e, VU_SR, 2, VU_MAX_BLOCK);
    return e;
}

static unsigned long long g_hash = 1469598103934665603ull;
static int g_nonfinite;

static void hash_sample(float v)
{
    union { float f; unsigned int u; } c;
    c.f = v;
    g_hash ^= (unsigned long long)c.u;
    g_hash *= 1099511628211ull;
}

static void vu_pump(PL_PolyEngine* e, int blocks)
{
    int b, i;
    for (b = 0; b < blocks; ++b) {
        for (i = 0; i < VU_BLOCK; ++i) {
            g_phase += 2.0f * (float)VU_PI * 220.0f / (float)VU_SR;
            if (g_phase > 2.0f * (float)VU_PI)
                g_phase -= 2.0f * (float)VU_PI;
            g_in[i] = 0.20f * (float)sin((double)g_phase);
            g_inR[i] = g_in[i];
            g_outL[i] = 0.0f;
            g_outR[i] = 0.0f;
        }
        {
            const float* in[2];
            float* out[2];
            in[0] = g_in;
            in[1] = g_inR;
            out[0] = g_outL;
            out[1] = g_outR;
            pl_poly_engine_process(e, in, out, 2, VU_BLOCK);
        }
        for (i = 0; i < VU_BLOCK; ++i) {
            if (!isfinite(g_outL[i]) || !isfinite(g_outR[i]))
                ++g_nonfinite;
            hash_sample(g_outL[i]);
            hash_sample(g_outR[i]);
        }
    }
}

static void vu_pump_ms(PL_PolyEngine* e, float ms)
{
    int n = (int)((ms * 0.001f * (float)VU_SR) / (float)VU_BLOCK + 0.5f);
    if (n < 1) n = 1;
    vu_pump(e, n);
}

static int vu_active(PL_PolyEngine* e)
{
    int v, n = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        if (pl_poly_engine_voice_state(e, v) != PL_VOICE_IDLE)
            ++n;
    return n;
}

static int vu_count_note(PL_PolyEngine* e, int note)
{
    int v, n = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (pl_poly_engine_voice_state(e, v) != PL_VOICE_IDLE
            && pl_poly_engine_voice_note(e, v) == note)
            ++n;
    }
    return n;
}

static int vu_has_primary(PL_PolyEngine* e, int note)
{
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (pl_poly_engine_voice_state(e, v) != PL_VOICE_IDLE
            && pl_poly_engine_voice_note(e, v) == note
            && !pl_poly_engine_voice_is_clone(e, v))
            return 1;
    }
    return 0;
}

static int vu_clone_count(PL_PolyEngine* e)
{
    int v, n = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        if (pl_poly_engine_voice_state(e, v) != PL_VOICE_IDLE
            && pl_poly_engine_voice_is_clone(e, v))
            ++n;
    return n;
}

/* Mittlere Pan-Position aus den Equal-Power-Gains (R - L). */
static float vu_pan_mean(PL_PolyEngine* e)
{
    int v, n = 0;
    float sum = 0.0f;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        float l, r;
        if (pl_poly_engine_voice_state(e, v) == PL_VOICE_IDLE)
            continue;
        l = pl_poly_engine_voice_pan(e, v, 0);
        r = pl_poly_engine_voice_pan(e, v, 1);
        sum += (r - l);
        ++n;
    }
    return (n > 0) ? sum / (float)n : 0.0f;
}

static int vu_has_stereo(PL_PolyEngine* e)
{
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        float l, r;
        if (pl_poly_engine_voice_state(e, v) == PL_VOICE_IDLE)
            continue;
        l = pl_poly_engine_voice_pan(e, v, 0);
        r = pl_poly_engine_voice_pan(e, v, 1);
        if (fabsf(l - r) > 0.05f)
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/*                      Instance-Render-Harness                       */
/* ------------------------------------------------------------------ */

typedef struct {
    double phase;
    int    nonfinite;
} VuInstState;

static void vu_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

static PL_Instance* vu_make_instance(const PL_ParamBlock* b, int channels)
{
    PL_Instance* s = pl_instance_create();
    if (s == NULL)
        return NULL;
    if (pl_instance_prepare(s, VU_SR, VU_MAX_BLOCK, channels, channels, b)
        != 0) {
        pl_instance_destroy(&s);
        return NULL;
    }
    pl_instance_set_param(s, PL_PARAM_MAX_VOICES,
                          b->value[PL_PARAM_MAX_VOICES]);
    pl_instance_service(s);
    return s;
}

static void vu_inst_set_live(PL_Instance* s, PL_ParamId id, float v)
{
    pl_instance_set_param(s, id, v);
    pl_instance_service(s);
}

/* Rendert `blocks` Bloecke; `events` gilt im ersten Block. */
static void vu_inst_pump(PL_Instance* s, PL_ParamBlock* b, int blocks,
                         int blockSize, const PL_MidiInEvent* events,
                         int nEvents, VuInstState* st, int rich)
{
    int guard, i;
    PL_ParamBlock cur;
    PL_MidiOutEvent oev[4];
    (void)b;
    for (guard = 0; guard < blocks; ++guard) {
        PL_InstanceState is;
        pl_instance_state_get(s, &is);
        for (i = 0; i < PL_PARAM_COUNT; ++i)
            cur.value[i] = is.param[i];
        cur.generation = (unsigned)guard + 1u;

        for (i = 0; i < blockSize; ++i) {
            /* st->phase ist die Phase eines 220-Hz-Traegers; die Faktoren
             * erzeugen daraus C4/E4/G4/B4 bei korrekter Frequenz. */
            const double ph = st->phase;
            if (rich) {
                g_in[i] = (float)(0.10 * sin(ph * 261.63 / 220.0)
                                + 0.09 * sin(ph * 329.63 / 220.0)
                                + 0.08 * sin(ph * 392.00 / 220.0)
                                + 0.07 * sin(ph * 493.88 / 220.0));
            } else {
                g_in[i] = (float)(0.28 * sin(ph));
            }
            st->phase += 2.0 * VU_PI * 220.0 / VU_SR;
            if (st->phase > 2.0 * VU_PI)
                st->phase -= 2.0 * VU_PI;
            g_inR[i] = g_in[i];
            g_outL[i] = 0.0f;
            g_outR[i] = 0.0f;
        }

        pl_instance_begin_block(s, &cur);
        {
            const float* pins[2];
            float* pouts[2];
            int nOut = 0;
            pins[0] = g_in;
            pins[1] = g_inR;
            pouts[0] = g_outL;
            pouts[1] = g_outR;
            pl_instance_process(s, (const float* const*)pins, pouts, 2, 2,
                                blockSize, (guard == 0) ? events : NULL,
                                (guard == 0) ? nEvents : 0, oev, 4, &nOut);
        }
        pl_instance_service(s);

        for (i = 0; i < blockSize; ++i) {
            if (!isfinite(g_outL[i]) || !isfinite(g_outR[i]))
                ++st->nonfinite;
        }
    }
}

static int vu_ui_sorted_notes(const PL_UiState* ui, int out[PL_MAX_VOICES])
{
    int v, n = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (ui->voiceState[v] != PL_VOICE_IDLE && ui->voiceNote[v] >= 0)
            out[n++] = ui->voiceNote[v];
    }
    /* Aufsteigend, stabil. */
    for (v = 1; v < n; ++v) {
        const int key = out[v];
        int j = v - 1;
        while (j >= 0 && out[j] > key) {
            out[j + 1] = out[j];
            --j;
        }
        out[j + 1] = key;
    }
    return n;
}

static PL_MidiInEvent vu_note_event(int type, int note, int velocity)
{
    PL_MidiInEvent e = {0};

    memset(&e, 0, sizeof(e));
    e.sampleOffset = 0;
    e.type = type;
    e.channel = 1;
    e.note = note;
    e.velocity = velocity;
    return e;
}

/* ------------------------------------------------------------------ */
/* VU1: Off (1x) -- eine Stimme, keine Kopien, deterministisch        */
/* ------------------------------------------------------------------ */
static void test_vu1(void)
{
    PL_PolyEngine* e;
    unsigned long long h1, h2;
    int ok, mode;
    char buf[200];

    /* MIDI Poly: eine Note -> genau eine Stimme, keine Kopie. */
    e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_OFF, 0, 8, 0.0f,
                  PL_PORTAMENTO_OFF);
    ok = (e != NULL);
    if (e != NULL) {
        g_phase = 0.0f;
        pl_poly_engine_note_on(e, 60, 100);
        vu_pump_ms(e, 200.0f);
        ok = ok && (vu_active(e) == 1) && (vu_clone_count(e) == 0)
             && vu_has_primary(e, 60);
        pl_poly_engine_destroy(&e);
    }
    vu_check("VU1a", ok, "MIDI Poly Off: 1 Stimme, 0 Kopien, Primaer aktiv");

    /* MIDI Mono: ceiling 1, wirksame Stimmenzahl 1. */
    e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_OFF, 1, 8, 0.0f,
                  PL_PORTAMENTO_OFF);
    ok = (e != NULL);
    if (e != NULL) {
        pl_poly_engine_set_voice_ceiling(e, 1);
        g_phase = 0.0f;
        pl_poly_engine_note_on(e, 60, 100);
        vu_pump_ms(e, 120.0f);
        ok = ok && (pl_poly_engine_get_effective_max_voices(e) == 1)
             && (vu_active(e) == 1);
        snprintf(buf, sizeof(buf), "MIDI Mono Off: ceiling=%d active=%d",
                 pl_poly_engine_get_effective_max_voices(e), vu_active(e));
        pl_poly_engine_destroy(&e);
    } else {
        snprintf(buf, sizeof(buf), "Engine-Erzeugung fehlgeschlagen");
    }
    vu_check("VU1b", ok, buf);

    /* Determinismus ueber alle vier Modi bei Off. */
    ok = 1;
    for (mode = 0; mode < 4; ++mode) {
        const int maxV = 8;
        const int mono = (mode == 1) ? 1 : 0;
        PL_PolyEngine* a = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_OFF,
                                     mono, maxV, 0.0f, PL_PORTAMENTO_OFF);
        PL_PolyEngine* b = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_OFF,
                                     mono, maxV, 0.0f, PL_PORTAMENTO_OFF);
        if (a == NULL || b == NULL) {
            ok = 0;
            if (a != NULL) pl_poly_engine_destroy(&a);
            if (b != NULL) pl_poly_engine_destroy(&b);
            continue;
        }
        if (mode == 2 || mode == 3) {
            static const int notes[3] = { 60, 64, 67 };
            float factors[3];
            float pans[3] = { -0.6f, 0.0f, 0.6f };
            int k;
            for (k = 0; k < 3; ++k)
                factors[k] = vu_note_factor(notes[k]);
            pl_poly_engine_set_harmony_voices(a, 3, notes, factors);
            pl_poly_engine_set_harmony_pans(a, 3, pans);
            pl_poly_engine_set_harmony_voices(b, 3, notes, factors);
            pl_poly_engine_set_harmony_pans(b, 3, pans);
        } else {
            pl_poly_engine_note_on(a, 60, 100);
            pl_poly_engine_note_on(b, 60, 100);
        }
        g_phase = 0.0f;
        g_hash = 1469598103934665603ull;
        vu_pump_ms(a, 120.0f);
        h1 = g_hash;
        g_phase = 0.0f;
        g_hash = 1469598103934665603ull;
        vu_pump_ms(b, 120.0f);
        h2 = g_hash;
        if (h1 != h2)
            ok = 0;
        if (vu_clone_count(a) != 0)
            ok = 0;
        pl_poly_engine_destroy(&a);
        pl_poly_engine_destroy(&b);
    }
    vu_check("VU1c", ok, "Off (1x) deterministisch in Poly/Mono/Scale/Chord");

    /* FNV-1a-Basis-Hash fuer die externen Goldens dokumentieren. */
    e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_OFF, 0, 8, 0.0f,
                  PL_PORTAMENTO_OFF);
    if (e != NULL) {
        g_phase = 0.0f;
        g_nonfinite = 0;
        g_hash = 1469598103934665603ull;
        pl_poly_engine_note_on(e, 60, 100);
        vu_pump_ms(e, 200.0f);
        snprintf(buf, sizeof(buf), "Off-Referenz-Hash %016llx (keine NaN=%d)",
                 g_hash, g_nonfinite);
        vu_check("VU1d", g_nonfinite == 0, buf);
        pl_poly_engine_destroy(&e);
    }
}

/* ------------------------------------------------------------------ */
/* VU2: MIDI Poly 2x/3x/4x                                            */
/* ------------------------------------------------------------------ */
static void test_vu2(void)
{
    int k;
    for (k = 2; k <= 4; ++k) {
        const int uni = k - 1;
        PL_PolyEngine* e = vu_engine(PL_VOICE_MOTOR_VOCODER, uni, 0, 8, 0.0f,
                                     PL_PORTAMENTO_OFF);
        int ok = (e != NULL);
        char tag[16], buf[200];
        snprintf(tag, sizeof(tag), "VU2%d", k);
        if (e == NULL) {
            snprintf(buf, sizeof(buf), "Engine fehlt");
            vu_check(tag, 0, buf);
            continue;
        }
        g_phase = 0.0f;
        g_nonfinite = 0;
        pl_poly_engine_note_on(e, 60, 100);
        vu_pump_ms(e, 160.0f);
        ok = ok && (vu_active(e) == k) && (vu_count_note(e, 60) == k);
        ok = ok && vu_has_stereo(e) && (fabsf(vu_pan_mean(e)) < 0.03f);
        /* Doppeltes Note-On verdoppelt nicht. */
        pl_poly_engine_note_on(e, 60, 100);
        vu_pump_ms(e, 40.0f);
        ok = ok && (vu_active(e) == k);
        {
            const int actBefore = vu_active(e);
            const int noteBefore = vu_count_note(e, 60);
            const float panMean = vu_pan_mean(e);
            const int stereo = vu_has_stereo(e);
            /* Note-Off raeumt ALLE K. */
            pl_poly_engine_note_off(e, 60);
            vu_pump_ms(e, 140.0f);
            ok = ok && (vu_active(e) == 0) && (g_nonfinite == 0);
            snprintf(buf, sizeof(buf),
                     "%dx: aktiv=%d note=%d panMean=%.4f stereo=%d "
                     "nach Off aktiv=%d nan=%d",
                     k, actBefore, noteBefore, (double)panMean, stereo,
                     vu_active(e), g_nonfinite);
        }
        pl_poly_engine_destroy(&e);
        vu_check(tag, ok, buf);
    }
}

/* ------------------------------------------------------------------ */
/* VU3: Clone-First-Stealing in 3x @ Max Voices 12                    */
/* ------------------------------------------------------------------ */
static void test_vu3(void)
{
    static const int chord[4] = { 60, 64, 67, 71 };
    static const int fresh[4] = { 62, 65, 69, 72 };
    PL_PolyEngine* e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_3X, 0, 12,
                                 0.0f, PL_PORTAMENTO_OFF);
    int ok = (e != NULL), i;
    char buf[240];

    if (e == NULL) {
        vu_check("VU3", 0, "Engine fehlt");
        return;
    }
    g_phase = 0.0f;
    g_nonfinite = 0;
    for (i = 0; i < 4; ++i)
        pl_poly_engine_note_on(e, chord[i], 100);
    vu_pump_ms(e, 160.0f);
    ok = ok && (vu_active(e) == 12);

    /* Fuenfte Taste: nur eine Kopie weicht, alle Primaerstimmen bleiben. */
    pl_poly_engine_note_on(e, 65, 100);
    vu_pump_ms(e, 40.0f);
    for (i = 0; i < 4; ++i)
        ok = ok && vu_has_primary(e, chord[i]);
    ok = ok && vu_has_primary(e, 65) && (vu_active(e) == 12);

    /* Alte Toene loslassen, vier neue spielen -> wieder 4 x 3. */
    for (i = 0; i < 4; ++i)
        pl_poly_engine_note_off(e, chord[i]);
    for (i = 0; i < 4; ++i)
        pl_poly_engine_note_on(e, fresh[i], 100);
    vu_pump_ms(e, 120.0f);
    for (i = 0; i < 4; ++i)
        ok = ok && (vu_count_note(e, fresh[i]) == 3);
    ok = ok && (vu_active(e) == 12) && (g_nonfinite == 0);

    snprintf(buf, sizeof(buf),
             "12 Stimmen, 5. Taste stiehlt 1 Kopie, danach %d/%d/%d/%d",
             vu_count_note(e, fresh[0]), vu_count_note(e, fresh[1]),
             vu_count_note(e, fresh[2]), vu_count_note(e, fresh[3]));
    pl_poly_engine_destroy(&e);
    vu_check("VU3", ok, buf);
}

/* ------------------------------------------------------------------ */
/* VU4: Adaptives Fill                                                */
/* ------------------------------------------------------------------ */
static void test_vu4(void)
{
    static const int chord[4] = { 60, 64, 67, 71 };
    PL_PolyEngine* e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_FILL, 0, 12,
                                 0.0f, PL_PORTAMENTO_OFF);
    int ok = (e != NULL), i;
    char buf[260];

    if (e == NULL) {
        vu_check("VU4a", 0, "Engine fehlt");
        return;
    }
    g_phase = 0.0f;
    g_nonfinite = 0;

    /* Gestaffelter Akkord, jeweils < 40 ms auseinander. */
    for (i = 0; i < 4; ++i) {
        pl_poly_engine_note_on(e, chord[i], 100);
        vu_pump_ms(e, (i == 3) ? 10.0f : 8.0f);
    }
    /* Vor Ablauf der Entprellung: nur 4 Primaerstimmen. */
    ok = ok && (vu_active(e) == 4);
    snprintf(buf, sizeof(buf), "nach 24 ms: aktiv=%d (soll 4)",
             vu_active(e));
    vu_check("VU4a", ok, buf);

    /* Nach > 40 ms: alle 12 Stimmen, gleichmaessig 3 pro Note. */
    vu_pump_ms(e, 80.0f);
    ok = ok && (vu_active(e) == 12);
    for (i = 0; i < 4; ++i)
        ok = ok && (vu_count_note(e, chord[i]) == 3);

    /* Transiente 5. Taste 20 ms: nur 1 Kopie, Primaerstimmen ruhig. */
    pl_poly_engine_note_on(e, 65, 100);
    vu_pump_ms(e, 20.0f);
    for (i = 0; i < 4; ++i)
        ok = ok && vu_has_primary(e, chord[i]);
    pl_poly_engine_note_off(e, 65);
    vu_pump_ms(e, 100.0f);
    ok = ok && (vu_active(e) == 12) && (vu_count_note(e, 65) == 0);
    ok = ok && (g_nonfinite == 0);
    snprintf(buf, sizeof(buf),
             "Fill: 4 -> 12, transient 1 Kopie, danach aktiv=%d nan=%d",
             vu_active(e), g_nonfinite);
    pl_poly_engine_destroy(&e);
    vu_check("VU4b", ok, buf);

    /* 6 + 6 -> 4 + 4 + 4 beim dritten Ton. */
    e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_FILL, 0, 12, 0.0f,
                  PL_PORTAMENTO_OFF);
    ok = (e != NULL);
    if (e != NULL) {
        g_phase = 0.0f;
        g_nonfinite = 0;
        pl_poly_engine_note_on(e, 60, 100);
        pl_poly_engine_note_on(e, 67, 100);
        vu_pump_ms(e, 120.0f);
        ok = ok && (vu_count_note(e, 60) == 6) && (vu_count_note(e, 67) == 6);
        pl_poly_engine_note_on(e, 64, 100);
        vu_pump_ms(e, 120.0f);
        ok = ok && (vu_count_note(e, 60) == 4)
             && (vu_count_note(e, 64) == 4) && (vu_count_note(e, 67) == 4);
        ok = ok && (vu_active(e) == 12) && (g_nonfinite == 0);
        snprintf(buf, sizeof(buf), "Rebalance: %d/%d/%d nan=%d",
                 vu_count_note(e, 60), vu_count_note(e, 64),
                 vu_count_note(e, 67), g_nonfinite);
        pl_poly_engine_destroy(&e);
        vu_check("VU4c", ok, buf);
    } else {
        vu_check("VU4c", 0, "Engine fehlt");
    }
}

/* ------------------------------------------------------------------ */
/* VU5: MIDI Mono Unison, Legato, klickfreie Reduktion                */
/* ------------------------------------------------------------------ */
static void test_vu5(void)
{
    PL_PolyEngine* e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_4X, 1, 8,
                                 200.0f, PL_PORTAMENTO_LEGATO);
    int ok = (e != NULL), v;
    char buf[240];

    if (e == NULL) {
        vu_check("VU5a", 0, "Engine fehlt");
        return;
    }
    g_phase = 0.0f;
    g_nonfinite = 0;

    pl_poly_engine_note_on(e, 60, 100);
    vu_pump_ms(e, 160.0f);
    ok = ok && (vu_active(e) == 4) && vu_has_stereo(e)
         && (fabsf(vu_pan_mean(e)) < 0.03f);

    /* Legato: alle 4 Stimmen uebernehmen 67 in-place, kein STEALING. */
    pl_poly_engine_note_takeover_vel(e, 67, 100);
    ok = ok && (vu_count_note(e, 67) == 4);
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (pl_poly_engine_voice_state(e, v) != PL_VOICE_IDLE
            && pl_poly_engine_voice_state(e, v) == PL_VOICE_STEALING)
            ok = 0;
    }
    vu_pump_ms(e, 120.0f);
    ok = ok && (vu_active(e) == 4);

    /* Live 4x -> Off: Kopien blenden aus, am Ende aktiv <= 1. */
    pl_poly_engine_set_unison_mode(e, PL_UNISON_OFF, 1);
    vu_pump_ms(e, 200.0f);
    ok = ok && (vu_active(e) <= 1) && (g_nonfinite == 0);
    snprintf(buf, sizeof(buf),
             "Mono Takeover=4, nach Off aktiv=%d nan=%d",
             vu_active(e), g_nonfinite);
    pl_poly_engine_destroy(&e);
    vu_check("VU5a", ok, buf);

    /* Fill in MIDI Mono: 8 Stimmen sofort, Note-Off raeumt alle. */
    e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_FILL, 1, 8, 0.0f,
                  PL_PORTAMENTO_OFF);
    ok = (e != NULL);
    if (e != NULL) {
        g_phase = 0.0f;
        g_nonfinite = 0;
        pl_poly_engine_note_on(e, 60, 100);
        vu_pump_ms(e, 120.0f);
        ok = ok && (vu_active(e) == 8);
        pl_poly_engine_note_off(e, 60);
        vu_pump_ms(e, 160.0f);
        ok = ok && (vu_active(e) == 0) && (g_nonfinite == 0);
        snprintf(buf, sizeof(buf), "Mono Fill: 8 -> nach Off aktiv=%d",
                 vu_active(e));
        pl_poly_engine_destroy(&e);
        vu_check("VU5b", ok, buf);
    } else {
        vu_check("VU5b", 0, "Engine fehlt");
    }
}

/* ------------------------------------------------------------------ */
/* VU6: Scale / MIDI Chord Basis-Slots stabil                         */
/* ------------------------------------------------------------------ */
static void test_vu6(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    VuInstState st;
    PL_UiState ui;
    PL_MidiInEvent ev[1] = {0};

    int base[PL_MAX_VOICES], after[PL_MAX_VOICES];
    int baseSlot[PL_MAX_VOICES];
    int nBase, nAfter, i, ok;
    char buf[260];

    /* Scale, 3rd Above (nBase = 1), 4x -> 4 gleiche Noten. */
    vu_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_SCALE;
    b.value[PL_PARAM_ENGINE_MOTOR] = 3.0f;   /* WSOLA, kurze Latenz */
    b.value[PL_PARAM_MAX_VOICES]   = 8.0f;
    b.value[PL_PARAM_GLIDE_MS]     = 0.0f;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;
    b.value[PL_PARAM_HARMONY_VOICING] = 0.0f;
    s = vu_make_instance(&b, 2);
    ok = (s != NULL);
    if (s == NULL) {
        vu_check("VU6a", 0, "Instanz fehlt");
        return;
    }
    memset(&st, 0, sizeof(st));
    ev[0] = vu_note_event(PL_MIDIIN_NOTE_ON, 60, 100);
    vu_inst_pump(s, &b, 260, VU_BLOCK, ev, 1, &st, 0);
    pl_instance_get_ui(s, &ui);
    nBase = vu_ui_sorted_notes(&ui, base);
    ok = ok && (nBase >= 1);

    vu_inst_set_live(s, PL_PARAM_VOICE_UNISON, 3.0f);   /* 4x */
    memset(&st, 0, sizeof(st));
    vu_inst_pump(s, &b, 80, VU_BLOCK, NULL, 0, &st, 0);
    pl_instance_get_ui(s, &ui);
    nAfter = vu_ui_sorted_notes(&ui, after);
    ok = ok && (nAfter == 4);
    for (i = 1; i < nAfter; ++i)
        ok = ok && (after[i] == after[0]);
    ok = ok && (st.nonfinite == 0);

    vu_inst_set_live(s, PL_PARAM_VOICE_UNISON, 4.0f);   /* Fill */
    memset(&st, 0, sizeof(st));
    vu_inst_pump(s, &b, 80, VU_BLOCK, NULL, 0, &st, 0);
    pl_instance_get_ui(s, &ui);
    nAfter = vu_ui_sorted_notes(&ui, after);
    ok = ok && (nAfter == 8) && (st.nonfinite == 0);

    vu_inst_set_live(s, PL_PARAM_VOICE_UNISON, 0.0f);
    memset(&st, 0, sizeof(st));
    vu_inst_pump(s, &b, 120, VU_BLOCK, NULL, 0, &st, 0);
    pl_instance_get_ui(s, &ui);
    nAfter = vu_ui_sorted_notes(&ui, after);
    ok = ok && (nAfter == 1) && (after[0] == base[0]);
    snprintf(buf, sizeof(buf),
             "Scale: nBase=%d, 4x=%d, Fill=%d, Off=%d (Note %d stabil)",
             nBase, 4, 8, nAfter, base[0]);
    pl_instance_destroy(&s);
    vu_check("VU6a", ok, buf);

    /* MIDI Chord SATB (nBase = 4) + 2x @ Max Voices 8. */
    /* SATB Choir (nBase = 4) im Scale-Modus: derselbe Expander wie MIDI
     * Chord, aber ohne Abhaengigkeit von der Akkorderkennung. */
    vu_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_SCALE;
    b.value[PL_PARAM_ENGINE_MOTOR] = 3.0f;
    b.value[PL_PARAM_MAX_VOICES]   = 8.0f;
    b.value[PL_PARAM_GLIDE_MS]     = 0.0f;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;
    b.value[PL_PARAM_HARMONY_VOICING] = 10.0f;  /* SATB Choir */
    s = vu_make_instance(&b, 2);
    ok = (s != NULL);
    if (s == NULL) {
        vu_check("VU6b", 0, "Instanz fehlt");
        return;
    }
    memset(&st, 0, sizeof(st));
    vu_inst_pump(s, &b, 260, VU_BLOCK, NULL, 0, &st, 0);
    pl_instance_get_ui(s, &ui);
    nBase = vu_ui_sorted_notes(&ui, base);
    ok = ok && (nBase >= 2);
    for (i = 0; i < nBase && i < PL_MAX_VOICES; ++i)
        baseSlot[i] = ui.voiceNote[i];
    vu_inst_set_live(s, PL_PARAM_VOICE_UNISON, 1.0f);   /* 2x */
    memset(&st, 0, sizeof(st));
    vu_inst_pump(s, &b, 80, VU_BLOCK, NULL, 0, &st, 0);
    pl_instance_get_ui(s, &ui);
    nAfter = vu_ui_sorted_notes(&ui, after);
    ok = ok && (nAfter == 8);
    /* Basis-Noten in den ersten nBase Slots bleiben unveraendert. */
    for (i = 0; i < nBase; ++i)
        ok = ok && (ui.voiceState[i] != PL_VOICE_IDLE)
             && (ui.voiceNote[i] == baseSlot[i]);
    ok = ok && (st.nonfinite == 0);
    snprintf(buf, sizeof(buf),
             "SATB: nBase=%d -> 2x aktiv=%d mask=%04x root=%d q=%d nan=%d",
             nBase, nAfter, (unsigned)ui.harmonyMask, ui.chordRootPc,
             ui.chordQuality, st.nonfinite);
    pl_instance_destroy(&s);
    vu_check("VU6b", ok, buf);
}

/* ------------------------------------------------------------------ */
/* VU7: Portamento 1:1-Akkordpaarung mit Unison                       */
/* ------------------------------------------------------------------ */
static float vu_voice_factor_note(PL_PolyEngine* e, int note, int which)
{
    int v, seen = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (pl_poly_engine_voice_state(e, v) == PL_VOICE_IDLE)
            continue;
        if (pl_poly_engine_voice_note(e, v) != note)
            continue;
        if (seen == which)
            return pl_poly_engine_voice_smoothed_factor(e, v);
        ++seen;
    }
    return -1.0f;
}

static void test_vu7(void)
{
    PL_PolyEngine* e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_2X, 0, 8,
                                 500.0f, PL_PORTAMENTO_LEGATO);
    const float target65 = vu_note_factor(65);
    const float start64 = vu_note_factor(64);
    float a, b;
    int ok = (e != NULL);
    char buf[240];

    if (e == NULL) {
        vu_check("VU7", 0, "Engine fehlt");
        return;
    }
    g_phase = 0.0f;
    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 67, 100);
    /* 6 Zeitkonstanten (500 ms): der erste Akkord ist sicher eingeschwungen. */
    vu_pump_ms(e, 3000.0f);
    pl_poly_engine_note_off(e, 60);
    pl_poly_engine_note_off(e, 64);
    pl_poly_engine_note_off(e, 67);
    vu_pump_ms(e, 20.0f);

    pl_poly_engine_note_on(e, 65, 100);
    pl_poly_engine_note_on(e, 69, 100);
    pl_poly_engine_note_on(e, 72, 100);
    vu_pump_ms(e, 150.0f);

    {
        int dbg;
        printf("        VU7 INFO voices:");
        for (dbg = 0; dbg < PL_MAX_VOICES; ++dbg) {
            if (pl_poly_engine_voice_state(e, dbg) == PL_VOICE_IDLE)
                continue;
            printf(" n%d%s=%.4f", pl_poly_engine_voice_note(e, dbg),
                   pl_poly_engine_voice_is_clone(e, dbg) ? "c" : "p",
                   (double)pl_poly_engine_voice_smoothed_factor(e, dbg));
        }
        printf("\n");
    }
    a = vu_voice_factor_note(e, 65, 0);
    b = vu_voice_factor_note(e, 65, 1);
    ok = ok && (a > 0.0f) && (b > 0.0f);
    ok = ok && (fabsf(a - b) < 0.02f);
    ok = ok && (a > start64 + 1.0e-3f) && (a < target65 - 1.0e-3f);
    snprintf(buf, sizeof(buf),
             "F4-Kopien: %.4f / %.4f (Start E4 %.4f, Ziel %.4f)",
             (double)a, (double)b, (double)start64, (double)target65);
    pl_poly_engine_destroy(&e);
    vu_check("VU7", ok, buf);
}

/* ------------------------------------------------------------------ */
/* VU8: Reconfigure-Swap mit Fill                                     */
/* ------------------------------------------------------------------ */
static void test_vu8(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    VuInstState st;
    PL_UiState ui;
    PL_MidiInEvent ev[2] = {0};

    int ok;

    vu_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_ENGINE_MOTOR] = 0.0f;   /* Phase Vocoder */
    b.value[PL_PARAM_FFT_SIZE]     = 1.0f;   /* 2048 */
    b.value[PL_PARAM_MAX_VOICES]   = 8.0f;
    b.value[PL_PARAM_GLIDE_MS]     = 0.0f;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;
    b.value[PL_PARAM_VOICE_UNISON] = 4.0f;   /* Fill */
    s = vu_make_instance(&b, 2);
    ok = (s != NULL);
    if (s == NULL) {
        vu_check("VU8", 0, "Instanz fehlt");
        return;
    }
    ev[0] = vu_note_event(PL_MIDIIN_NOTE_ON, 60, 100);
    ev[1] = vu_note_event(PL_MIDIIN_NOTE_ON, 67, 100);
    memset(&st, 0, sizeof(st));
    vu_inst_pump(s, &b, 200, VU_BLOCK, ev, 2, &st, 0);
    pl_instance_get_ui(s, &ui);
    ok = ok && (ui.activeVoices == 8);

    /* FFT 2048 -> 4096: Swap mit Priming + 15-ms-Crossfade. */
    vu_inst_set_live(s, PL_PARAM_FFT_SIZE, 3.0f);
    memset(&st, 0, sizeof(st));
    vu_inst_pump(s, &b, 300, VU_BLOCK, NULL, 0, &st, 0);
    pl_instance_get_ui(s, &ui);
    ok = ok && (ui.activeVoices == 8) && (st.nonfinite == 0);
    {
        char buf[200];
        snprintf(buf, sizeof(buf), "nach FFT-Swap aktiv=%d nan=%d",
                 ui.activeVoices, st.nonfinite);
        vu_check("VU8", ok, buf);
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* VU9: Humanize + Formant Spread auf Unison-Kopien                   */
/* ------------------------------------------------------------------ */
static void test_vu9(void)
{
    PL_PolyEngine* e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_4X, 1, 8,
                                 0.0f, PL_PORTAMENTO_OFF);
    PL_HumanizeParams hp;
    float cents[PL_HUMANIZE_MAX_VOICES] = { 0 };
    float delay[PL_HUMANIZE_MAX_VOICES] = { 0 };
    float fmt[PL_HUMANIZE_MAX_VOICES] = { 0 };
    float gain[PL_HUMANIZE_MAX_VOICES] = { 0 };
    int ok = (e != NULL), v, nCents = 0, nDelay = 0, nFmt = 0;
    char buf[240];

    if (e == NULL) {
        vu_check("VU9", 0, "Engine fehlt");
        return;
    }
    memset(&hp, 0, sizeof(hp));
    hp.amount = 0.60f;
    hp.timingMs = 12.0f;
    hp.detuneCents = 10.0f;
    hp.scoop = 0.35f;
    hp.dynamics = 0.30f;
    hp.formantSpreadPct = 10.0f;
    hp.retriggerMs = 0.0f;
    pl_poly_engine_set_humanize(e, &hp);
    pl_poly_engine_set_formant_mode(e, 1);

    g_phase = 0.0f;
    g_nonfinite = 0;
    pl_poly_engine_note_on(e, 60, 100);
    vu_pump_ms(e, 240.0f);

    pl_poly_engine_get_humanize_telemetry(e, cents, delay, fmt, gain);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES && v < 4; ++v) {
        if (fabsf(cents[v]) > 1.0e-4f) ++nCents;
        if (delay[v] > 1.0e-4f) ++nDelay;
        if (fabsf(fmt[v]) > 1.0e-4f) ++nFmt;
    }
    ok = ok && (vu_active(e) == 4);
    ok = ok && (nCents >= 2) && (nDelay >= 2) && (nFmt >= 2);
    ok = ok && (g_nonfinite == 0);

    /* Stereo ist dekoriert: L != R (Formant/Timing je Stimme). */
    {
        double dl = 0.0, dr = 0.0, dd = 0.0;
        int i;
        for (i = 0; i < VU_BLOCK; ++i) {
            dl += (double)g_outL[i] * g_outL[i];
            dr += (double)g_outR[i] * g_outR[i];
            dd += ((double)g_outL[i] - g_outR[i])
                * ((double)g_outL[i] - g_outR[i]);
        }
        ok = ok && (dd > 1.0e-8) && (dl > 1.0e-8) && (dr > 1.0e-8);
    }
    snprintf(buf, sizeof(buf),
             "Humanize-Kopien: cents=%d delay=%d formant=%d nan=%d",
             nCents, nDelay, nFmt, g_nonfinite);
    pl_poly_engine_destroy(&e);
    vu_check("VU9", ok, buf);
}

/* ------------------------------------------------------------------ */
/* VU10: RT-Guard & Stress                                            */
/* ------------------------------------------------------------------ */
static void test_vu10(void)
{
    static const int blockSizes[5] = { 1, 33, 64, 128, 512 };
    PL_PolyEngine* e;
    int ok = 1, bs, step, i, v, activeAtEnd = -1;
    char buf[220];

    /* Engine-Erzeugung (Allokationen) MUSS vor den RT-Guard. */
    e = vu_engine(PL_VOICE_MOTOR_VOCODER, PL_UNISON_FILL, 0, 16, 20.0f,
                  PL_PORTAMENTO_LEGATO);
    if (e == NULL) {
        vu_check("VU10", 0, "Engine fehlt");
        return;
    }
    pl_rt_guard_reset();
    pl_rt_guard_enter("VU10 stress");
    g_phase = 0.0f;
    g_nonfinite = 0;

    for (bs = 0; bs < 5; ++bs) {
        const int n = blockSizes[bs];
        for (step = 0; step < 200; ++step) {
            const int mode = (int)(step % 5);
            const int note = 48 + (int)((step * 7) % 32);
            int k;
            pl_poly_engine_set_unison_mode(e, mode, (step % 3) == 0);
            if ((step % 4) == 0)
                pl_poly_engine_note_on(e, note, 60 + (step % 60));
            else if ((step % 4) == 1)
                pl_poly_engine_note_off(e, note);
            else if ((step % 4) == 2) {
                for (k = 0; k < 4; ++k)
                    pl_poly_engine_note_on(e, 55 + k * 4, 90);
            } else if ((step % 4) == 3) {
                pl_poly_engine_all_notes_off(e);
            }
            for (i = 0; i < n; ++i) {
                g_phase += 2.0f * (float)VU_PI * 220.0f / (float)VU_SR;
                if (g_phase > 2.0f * (float)VU_PI)
                    g_phase -= 2.0f * (float)VU_PI;
                g_in[i] = 0.2f * (float)sin((double)g_phase);
                g_inR[i] = g_in[i];
                g_outL[i] = 0.0f;
                g_outR[i] = 0.0f;
            }
            {
                const float* in[2];
                float* out[2];
                in[0] = g_in;
                in[1] = g_inR;
                out[0] = g_outL;
                out[1] = g_outR;
                pl_poly_engine_process(e, in, out, 2, n);
            }
            for (i = 0; i < n; ++i)
                if (!isfinite(g_outL[i]) || !isfinite(g_outR[i]))
                    ++g_nonfinite;
        }
    }

    pl_poly_engine_all_notes_off(e);
    vu_pump_ms(e, 400.0f);
    activeAtEnd = vu_active(e);
    ok = ok && (g_nonfinite == 0) && (activeAtEnd == 0);
    for (v = 0; v < PL_MAX_VOICES; ++v)
        if (pl_poly_engine_voice_state(e, v) != PL_VOICE_IDLE)
            ok = 0;

    pl_rt_guard_exit();
    pl_poly_engine_destroy(&e);
    ok = ok && (pl_rt_guard_violation_count() == 0);
    snprintf(buf, sizeof(buf),
             "Stress: nan=%d aktiv=%d RT-Verstoesse=%u", g_nonfinite,
             activeAtEnd, (unsigned)pl_rt_guard_violation_count());
    vu_check("VU10", ok, buf);
}

/* ------------------------------------------------------------------ */
/* WP-119: Same-Note Re-Attach mit Unison (2x und Fill)               */
/* ------------------------------------------------------------------ */

static void wp119_set_unison_humanize(PL_PolyEngine* e)
{
    PL_HumanizeParams hp;
    memset(&hp, 0, sizeof(hp));
    hp.amount = 0.6f;
    hp.timingMs = 12.0f;
    hp.detuneCents = 10.0f;
    hp.scoop = 0.35f;
    hp.dynamics = 0.3f;
    hp.formantSpreadPct = 10.0f;
    hp.retriggerMs = 0.0f;
    hp.voiceCharacterPct = 0.0f;
    pl_poly_engine_set_humanize(e, &hp);
}

static int wp119_note_slots(PL_PolyEngine* e, int note, int* out, int maxOut)
{
    int v, n = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (pl_poly_engine_voice_state(e, v) != PL_VOICE_IDLE &&
            pl_poly_engine_voice_note(e, v) == note) {
            if (n < maxOut) out[n] = v;
            ++n;
        }
    }
    return n;
}

static void test_wp119_unison_mode(int mode, int maxV, const char* tag)
{
    PL_PolyEngine* ea = vu_engine(PL_VOICE_MOTOR_VOCODER, mode, 0, maxV, 0.0f, PL_PORTAMENTO_OFF);
    PL_PolyEngine* eb = vu_engine(PL_VOICE_MOTOR_VOCODER, mode, 0, maxV, 0.0f, PL_PORTAMENTO_OFF);
    int slots[PL_MAX_VOICES], now[PL_MAX_VOICES];
    int clone0[PL_MAX_VOICES];
    float pan0[PL_MAX_VOICES][2];
    float ca[PL_HUMANIZE_MAX_VOICES], da[PL_HUMANIZE_MAX_VOICES];
    float fa[PL_HUMANIZE_MAX_VOICES], ga[PL_HUMANIZE_MAX_VOICES];
    float cb[PL_HUMANIZE_MAX_VOICES], db[PL_HUMANIZE_MAX_VOICES];
    float fb[PL_HUMANIZE_MAX_VOICES], gb[PL_HUMANIZE_MAX_VOICES];
    int nSlots, nNow, i, v, ch, ok;
    char buf[280];

    if (ea == NULL || eb == NULL) {
        vu_check(tag, 0, "Engine fehlt");
        if (ea != NULL) pl_poly_engine_destroy(&ea);
        if (eb != NULL) pl_poly_engine_destroy(&eb);
        return;
    }
    wp119_set_unison_humanize(ea);
    wp119_set_unison_humanize(eb);

    g_phase = 0.0f;
    pl_poly_engine_note_on(ea, 60, 100);
    g_phase = 0.0f;
    pl_poly_engine_note_on(eb, 60, 100);
    g_phase = 0.0f;
    vu_pump_ms(ea, 160.0f);
    g_phase = 0.0f;
    vu_pump_ms(eb, 160.0f);

    nSlots = wp119_note_slots(ea, 60, slots, PL_MAX_VOICES);
    ok = (nSlots == ((mode == PL_UNISON_FILL) ? maxV : 2)) ? 1 : 0;
    if (vu_active(ea) != nSlots) ok = 0;
    for (i = 0; i < nSlots; ++i) {
        const int s = slots[i];
        clone0[s] = pl_poly_engine_voice_is_clone(ea, s);
        for (ch = 0; ch < 2; ++ch)
            pan0[s][ch] = pl_poly_engine_voice_pan(ea, s, ch);
        if (pl_poly_engine_voice_state(ea, s) != PL_VOICE_ACTIVE ||
            pl_poly_engine_voice_gain(ea, s) < 0.99f)
            ok = 0;
    }
    pl_poly_engine_get_humanize_telemetry(ea, ca, da, fa, ga);

    /* 0-ms-Seam: alle Primaer- und Kopie-Stimmen im gleichen Slot. */
    pl_poly_engine_note_off(ea, 60);
    pl_poly_engine_note_on(ea, 60, 100);
    nNow = wp119_note_slots(ea, 60, now, PL_MAX_VOICES);
    if (nNow != nSlots || vu_active(ea) != nSlots) ok = 0;
    for (i = 0; i < nSlots && i < nNow; ++i)
        if (now[i] != slots[i]) ok = 0;
    for (i = 0; i < nSlots; ++i) {
        const int s = slots[i];
        if (pl_poly_engine_voice_state(ea, s) != PL_VOICE_ACTIVE) ok = 0;
        if (pl_poly_engine_voice_is_clone(ea, s) != clone0[s]) ok = 0;
        for (ch = 0; ch < 2; ++ch)
            if (fabsf(pl_poly_engine_voice_pan(ea, s, ch) - pan0[s][ch]) > 1.0e-6f) ok = 0;
    }
    pl_poly_engine_get_humanize_telemetry(ea, cb, db, fb, gb);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        if (fabsf(cb[v] - ca[v]) >= 2.0f) ok = 0;
        if (fabsf(db[v] - da[v]) >= 0.05f) ok = 0;
    }
    snprintf(buf, sizeof(buf),
             "%s 0ms: %d Stimmen, gleiche Slots/Clones/Pan, kein "
             "Humanizer-Sprung",
             tag, nSlots);
    vu_check("VU11a", ok, buf);

    /* 10-ms-Seam mit gehaltener Kontrolle (Humanizer bleibt warm, Pan/Rang
     * unveraendert, keine Duplikate). */
    pl_poly_engine_note_off(ea, 60);
    g_phase = 0.0f;
    vu_pump_ms(ea, 10.0f);
    g_phase = 0.0f;
    vu_pump_ms(eb, 10.0f);
    pl_poly_engine_get_humanize_telemetry(ea, ca, da, fa, ga);
    pl_poly_engine_get_humanize_telemetry(eb, cb, db, fb, gb);
    ok = 1;
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        if (fabsf(ca[v] - cb[v]) >= 1.0e-4f) ok = 0;
        if (fabsf(da[v] - db[v]) >= 1.0e-4f) ok = 0;
        if (fabsf(fa[v] - fb[v]) >= 1.0e-4f) ok = 0;
        if (fabsf(ga[v] - gb[v]) >= 1.0e-4f) ok = 0;
    }
    pl_poly_engine_note_on(ea, 60, 100);
    nNow = wp119_note_slots(ea, 60, now, PL_MAX_VOICES);
    if (nNow != nSlots || vu_active(ea) != nSlots) ok = 0;
    for (i = 0; i < nSlots && i < nNow; ++i)
        if (now[i] != slots[i]) ok = 0;
    for (i = 0; i < nSlots; ++i) {
        const int s = slots[i];
        if (pl_poly_engine_voice_state(ea, s) != PL_VOICE_ACTIVE) ok = 0;
        if (pl_poly_engine_voice_is_clone(ea, s) != clone0[s]) ok = 0;
        for (ch = 0; ch < 2; ++ch)
            if (fabsf(pl_poly_engine_voice_pan(ea, s, ch) - pl_poly_engine_voice_pan(eb, s, ch)) >
                1.0e-4f)
                ok = 0;
    }
    pl_poly_engine_get_humanize_telemetry(ea, cb, db, fb, gb);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        if (fabsf(cb[v] - ca[v]) >= 2.0f) ok = 0;
        if (fabsf(db[v] - da[v]) >= 0.05f) ok = 0;
    }
    g_phase = 0.0f;
    vu_pump_ms(ea, 50.0f);
    g_phase = 0.0f;
    vu_pump_ms(eb, 50.0f);
    if (vu_active(ea) != nSlots || vu_count_note(ea, 60) != nSlots) ok = 0;
    for (i = 0; i < nSlots; ++i) {
        const int s = slots[i];
        if (pl_poly_engine_voice_state(ea, s) != PL_VOICE_ACTIVE ||
            pl_poly_engine_voice_gain(ea, s) < 0.99f)
            ok = 0;
    }
    pl_poly_engine_get_humanize_telemetry(ea, ca, da, fa, ga);
    pl_poly_engine_get_humanize_telemetry(eb, cb, db, fb, gb);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        if (fabsf(ca[v] - cb[v]) >= 1.0e-4f) ok = 0;
        if (fabsf(da[v] - db[v]) >= 1.0e-4f) ok = 0;
    }
    snprintf(buf, sizeof(buf), "%s 10ms: %d Stimmen, Slots/Clones/Pan stabil, Humanizer==Kontrolle",
             tag, nSlots);
    vu_check("VU11b", ok, buf);

    pl_poly_engine_destroy(&ea);
    pl_poly_engine_destroy(&eb);
}

/* ------------------------------------------------------------------ */
int main(void)
{
    printf("voice_unison: Start (WP-100)\n\n");

    test_vu1();
    test_vu2();
    test_vu3();
    test_vu4();
    test_vu5();
    test_vu6();
    test_vu7();
    test_vu8();
    test_vu9();
    test_vu10();
    test_wp119_unison_mode(PL_UNISON_2X, 8, "Unison 2x");
    test_wp119_unison_mode(PL_UNISON_FILL, 8, "Unison Fill");

    if (g_fail == 0) {
        printf("\nvoice_unison: PASS\n");
        return 0;
    }
    printf("\nvoice_unison: FAIL (%d Befund(e))\n", g_fail);
    return 1;
}
