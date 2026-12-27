/*
 * PitchLab - Tests fuer WP-92 Teil B: polyphones Portamento.
 *
 * Faelle PP1-PP11:
 *
 *   PP1  Off ist bit-identisch zum Bestand: ein Note-On startet sofort auf dem
 *        Ziel-Faktor (kein Glide).
 *   PP2  Legato-Akkordwechsel C-E-G -> C-F-A (Vocoder UND WSOLA): C bleibt
 *        stehen, F startet auf E und gleitet nach oben, A startet auf G und
 *        gleitet nach oben.
 *   PP3  Legato-Fenster vs. Always: nach 300 ms Pause snappt Legato, Always
 *        gleitet aus der zuletzt gespielten Note - sowohl im Poly- als auch im
 *        Mono-/Takeover-Pfad.
 *   PP4  FREE-Audit: Pitch-Offset-Wechsel gleitet mit glideMs = 80 ms und
 *        steht mit glideMs = 0 ms sofort.
 *   PP5  RT-Guard (keine Allokation im Audio-Pfad) und Determinismus
 *        (zwei Laeufe byte-identisch).
 *   PP6  Humanize + Portamento: kein Ein-Block-Snap des Glides.
 *   PP7  Always nach 2,5 s Pause inkl. Vocal-Pause (alle Motoren).
 *   PP8  Piano-Roll-Telemetrie zeigt den Zwischenwert, nicht das Ziel.
 *   PP9  Screenshot-Reproducer: Target Note + Humanize 65 % + Glide 481 ms +
 *        Portamento Always + Unison 3x (WSOLA/Vocoder): Ansatz nahe Ziel,
 *        stimmlose Pause haelt den Faktor, Re-Attack lockt sofort.
 *   PP10 Glide ist in Target Note von der Live-detF0 entkoppelt (Humanize
 *        0 % und 65 %): Sprung 220 -> 330 Hz wirkt in EINEM Block.
 *   PP11 Echtes MIDI-Portamento gleitet in Target Note + Humanize weiterhin
 *        ueber die Glide-Zeit und bleibt auf live detF0 kompensiert.
 *   PP15 Latest-Release-Cluster-Filter: nach Akkord-Schleifen/Pendeln wird nur
 *        der zuletzt losgelassene Akkord als Quelle genutzt (keine Geister).
 *   PP12 Akkord-Geschwister-Schutz: gestaffelte Akkordtoene gliden NICHT
 *        auseinander; ein >= 40 ms gehaltener Bass bleibt Glide-Quelle.
 *   PP13 Kontinuierliches Legato-Fenster (Off/Overlap/50/300/Always) fuer
 *        Luecken 0/30/100/400 ms in MIDI Poly und MIDI Mono.
 *   PP14 MIDI-Chord-Akkordpause (Chord Hold Off) zaehlt wie eine Stimmpause.
 *
 * Die Faktoren werden ueber die Engine-Telemetrie gemessen
 * (pl_poly_engine_voice_smoothed_factor), nicht ueber Audio-Analyse. Das ist
 * der direkteste Beleg fuer den Startpunkt des Glides.
 */

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "pl_poly_engine.h"
#include "pl_rt_guard.h"
#include "pl_instance.h"   /* PP14: MIDI-Chord-Akkordpause end-to-end */

#define PP_SR          ( 48000 )
#define PP_BLOCK       ( 128 )
#define PP_MAX_BLOCK   ( 512 )
#define PP_PI          ( 3.14159265358979323846 )
#define PP_NOTE_A4     ( 69 )

static int   g_failures;
static float g_phase;
static float g_inL[PP_BLOCK], g_inR[PP_BLOCK];
static float g_outL[PP_BLOCK], g_outR[PP_BLOCK];

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    return ok ? 0 : 1;
}

static float note_factor(int note)
{
    return (float)exp2(((double)note - (double)PP_NOTE_A4) / 12.0);
}

/* Engine mit fester A4-Referenz (Faktor = 2^((note-69)/12)), damit Noten einen
 * eindeutigen, pruefbaren Ziel-Faktor haben. */
static PL_PolyEngine* make_engine(int motor, int portamento, float glideMs)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;
    pl_poly_engine_set_motor(e, motor);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_fixed_reference_note(e, PP_NOTE_A4);
    pl_poly_engine_set_max_voices(e, 8);
    pl_poly_engine_set_glide_ms(e, glideMs);
    pl_poly_engine_set_portamento_mode(e, portamento);
    pl_poly_engine_prepare(e, (double)PP_SR, 2, PP_MAX_BLOCK);
    return e;
}

static void process_blocks(PL_PolyEngine* e, int nBlocks,
                           float* capture, int capMax, int* capPos)
{
    int b, i;
    for (b = 0; b < nBlocks; ++b) {
        for (i = 0; i < PP_BLOCK; ++i) {
            g_phase += 2.0f * (float)PP_PI * 220.0f / (float)PP_SR;
            if (g_phase > 2.0f * (float)PP_PI)
                g_phase -= 2.0f * (float)PP_PI;
            g_inL[i] = 0.1f * (float)sin((double)g_phase);
            g_inR[i] = g_inL[i];
            g_outL[i] = 0.0f;
            g_outR[i] = 0.0f;
        }
        {
            const float* in[2];
            float* out[2];
            in[0] = g_inL;
            in[1] = g_inR;
            out[0] = g_outL;
            out[1] = g_outR;
            pl_poly_engine_process(e, in, out, 2, PP_BLOCK);
        }
        if (capture != NULL && capPos != NULL && capMax > 0
            && *capPos + PP_BLOCK <= capMax) {
            memcpy(capture + *capPos, g_outL,
                   (size_t)PP_BLOCK * sizeof(float));
            *capPos += PP_BLOCK;
        }
    }
}

static void process_ms(PL_PolyEngine* e, float ms)
{
    int n = (int)((ms * 0.001f * (float)PP_SR) / (float)PP_BLOCK + 0.5f);
    if (n < 1)
        n = 1;
    process_blocks(e, n, NULL, 0, NULL);
}

static float factor_of(PL_PolyEngine* e, int note)
{
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (pl_poly_engine_voice_note(e, v) == note)
            return pl_poly_engine_voice_smoothed_factor(e, v);
    }
    return -1.0f;
}

/* ------------------------------------------------------------------ */
/* PP1: Off = sofort auf dem Ziel (kein Glide)                        */
/* ------------------------------------------------------------------ */

static int test_pp1(void)
{
    PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER,
                                   PL_PORTAMENTO_OFF, 80.0f);
    float f;
    int ok = 0;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    pl_poly_engine_note_on(e, 60, 100);
    f = factor_of(e, 60);
    ok = (f > 0.0f) && (fabsf(f - note_factor(60)) < 1.0e-4f);

    /* Auch nach etwas Audio bleibt der Faktor exakt am Ziel. */
    process_ms(e, 30.0f);
    {
        float f2 = factor_of(e, 60);
        ok = ok && (fabsf(f2 - note_factor(60)) < 1.0e-4f);
    }
    pl_poly_engine_destroy(&e);

    {
        char buf[180];
        snprintf(buf, sizeof(buf),
                 "Off: Startfaktor %.6f, Ziel %.6f (kein Glide)",
                 (double)f, (double)note_factor(60));
        return report("PP1", ok, buf);
    }
}

/* ------------------------------------------------------------------ */
/* PP2: Legato-Akkordwechsel C-E-G -> C-F-A                           */
/* ------------------------------------------------------------------ */

static int test_pp2_motor(int motor, const char* name)
{
    PL_PolyEngine* e = make_engine(motor, PL_PORTAMENTO_LEGATO, 80.0f);
    const float target60 = note_factor(60);
    const float target65 = note_factor(65);
    const float target69 = note_factor(69);
    const float start65 = note_factor(64);
    const float start69 = note_factor(67);
    float f60, f65, f69, f65b, f69b, f65end, f69end;
    int ok = 0;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 67, 100);
    /* Lange genug, dass der LEGATO-Glide des ersten Akkords (aus der jeweils
     * vorigen Note) eingeschwungen ist; glideMs ist eine Zeitkonstante. */
    process_ms(e, 1000.0f);

    pl_poly_engine_note_off(e, 60);
    pl_poly_engine_note_off(e, 64);
    pl_poly_engine_note_off(e, 67);
    process_ms(e, 30.0f);

    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 65, 100);
    pl_poly_engine_note_on(e, 69, 100);

    f60  = factor_of(e, 60);
    f65  = factor_of(e, 65);
    f69  = factor_of(e, 69);

    /* WP-92-Follow-up: Der Glide beginnt erst am Ende des Primings (die
     * Stimme ist vorher stumm), also erst nach ~30-90 ms je Motor messen. */
    process_ms(e, 150.0f);
    f65b = factor_of(e, 65);
    f69b = factor_of(e, 69);

    process_ms(e, 400.0f);
    f65end = factor_of(e, 65);
    f69end = factor_of(e, 69);
    pl_poly_engine_destroy(&e);

    ok = (f60 > 0.0f && fabsf(f60 - target60) < 2.0e-3f)
      && (f65 > 0.0f && fabsf(f65 - start65) < 2.0e-3f)
      && (f69 > 0.0f && fabsf(f69 - start69) < 2.0e-3f)
      && (f65b > f65 + 2.0e-3f)
      && (f65b < target65 - 2.0e-3f)
      && (f69b > f69 + 2.0e-3f)
      && (f69b < target69 - 2.0e-3f)
      && (fabsf(f65end - target65) < 1.0e-2f)
      && (fabsf(f69end - target69) < 1.0e-2f);

    {
        char buf[300];
        snprintf(buf, sizeof(buf),
                 "%s: C=%.4f (Ziel %.4f), F=%.4f->%.4f->%.4f "
                 "(Start %.4f, Ziel %.4f), A=%.4f->%.4f->%.4f "
                 "(Start %.4f, Ziel %.4f)",
                 name, (double)f60, (double)target60,
                 (double)f65, (double)f65b, (double)f65end,
                 (double)start65, (double)target65,
                 (double)f69, (double)f69b, (double)f69end,
                 (double)start69, (double)target69);
        return report("PP2", ok, buf);
    }
}

static int test_pp2(void)
{
    int failures = 0;
    failures += test_pp2_motor(PL_VOICE_MOTOR_VOCODER, "Vocoder");
    failures += test_pp2_motor(PL_VOICE_MOTOR_WSOLA, "WSOLA");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP3: Legato-Fenster (150 ms) vs. Always                            */
/* ------------------------------------------------------------------ */

static void trigger_note(PL_PolyEngine* e, int note, int monoPath)
{
    if (monoPath) {
        if (pl_poly_engine_note_takeover(e, note) < 0)
            pl_poly_engine_note_on(e, note, 100);
    } else {
        pl_poly_engine_note_on(e, note, 100);
    }
}

static int pp3_case(int mode, int monoPath, const char* label)
{
    PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER, mode, 80.0f);
    const float targetG = note_factor(67);
    const float startC  = note_factor(60);
    float f, fEnd;
    int ok = 0;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    trigger_note(e, 60, monoPath);
    process_ms(e, 200.0f);
    pl_poly_engine_note_off(e, 60);
    process_ms(e, 300.0f);            /* > 150 ms Pause */

    trigger_note(e, 67, monoPath);
    f = factor_of(e, 67);
    process_ms(e, 400.0f);
    fEnd = factor_of(e, 67);
    pl_poly_engine_destroy(&e);

    if (mode == PL_PORTAMENTO_LEGATO) {
        ok = (f > 0.0f) && (fabsf(f - targetG) < 1.0e-3f);
    } else {
        ok = (f > 0.0f) && (fabsf(f - startC) < 2.0e-3f)
          && (fabsf(fEnd - targetG) < 1.0e-2f);
    }

    {
        char buf[260];
        snprintf(buf, sizeof(buf),
                 "%s (%s): Start %.4f, Ende %.4f (Ziel G4 %.4f, C4 %.4f)",
                 label, monoPath ? "Mono/Takeover" : "Poly/Note-On",
                 (double)f, (double)fEnd, (double)targetG, (double)startC);
        return report("PP3", ok, buf);
    }
}

static int test_pp3(void)
{
    int failures = 0;
    failures += pp3_case(PL_PORTAMENTO_LEGATO, 0, "Legato");
    failures += pp3_case(PL_PORTAMENTO_LEGATO, 1, "Legato");
    failures += pp3_case(PL_PORTAMENTO_ALWAYS, 0, "Always");
    failures += pp3_case(PL_PORTAMENTO_ALWAYS, 1, "Always");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP4: FREE-Audit (Pitch-Offset mit und ohne Glide)                  */
/* ------------------------------------------------------------------ */

static int test_pp4(void)
{
    int failures = 0;
    const float offsetSemis = 2.0f;
    const float ratio = (float)exp2((double)offsetSemis / 12.0);

    /* (a) glideMs = 80: weich nachfuehren. */
    {
        PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER,
                                       PL_PORTAMENTO_OFF, 80.0f);
        float f0 = 0.0f, f1 = 0.0f, f2 = 0.0f, target = 0.0f;
        int ok = 0;
        if (e != NULL) {
            g_phase = 0.0f;
            pl_poly_engine_hold_note(e, 60);
            process_ms(e, 200.0f);
            f0 = factor_of(e, 60);
            target = f0 * ratio;
            pl_poly_engine_set_pitch_offset_semitones(e, offsetSemis);
            process_ms(e, 20.0f);
            f1 = factor_of(e, 60);
            process_ms(e, 400.0f);
            f2 = factor_of(e, 60);
            pl_poly_engine_destroy(&e);
            ok = (f0 > 0.0f)
              && (f1 > f0 + 2.0e-3f)
              && (f1 < target - 2.0e-3f)
              && (fabsf(f2 - target) < 1.0e-2f);
        }
        {
            char buf[240];
            snprintf(buf, sizeof(buf),
                     "FREE glide 80 ms: %.4f -> %.4f -> %.4f (Ziel %.4f)",
                     (double)f0, (double)f1, (double)f2, (double)target);
            failures += report("PP4a", ok, buf);
        }
    }

    /* (b) glideMs = 0: sofort am Ziel. */
    {
        PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER,
                                       PL_PORTAMENTO_OFF, 0.0f);
        float f0 = 0.0f, f1 = 0.0f, target = 0.0f;
        int ok = 0;
        if (e != NULL) {
            g_phase = 0.0f;
            pl_poly_engine_hold_note(e, 60);
            process_ms(e, 200.0f);
            f0 = factor_of(e, 60);
            target = f0 * ratio;
            pl_poly_engine_set_pitch_offset_semitones(e, offsetSemis);
            process_ms(e, 20.0f);
            f1 = factor_of(e, 60);
            pl_poly_engine_destroy(&e);
            ok = (f0 > 0.0f) && (fabsf(f1 - target) < 1.0e-3f);
        }
        {
            char buf[220];
            snprintf(buf, sizeof(buf),
                     "FREE glide 0 ms: %.4f -> %.4f (Ziel %.4f, sofort)",
                     (double)f0, (double)f1, (double)target);
            failures += report("PP4b", ok, buf);
        }
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP5: Determinismus + RT-Guard                                      */
/* ------------------------------------------------------------------ */

#define PP_CAP_BLOCKS  ( 120 )
#define PP_CAP_SAMPLES ( PP_CAP_BLOCKS * PP_BLOCK )

static void run_scenario(PL_PolyEngine* e, float* capture)
{
    int pos = 0;

    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 67, 100);
    process_blocks(e, 20, capture, PP_CAP_SAMPLES, &pos);

    pl_poly_engine_note_off(e, 60);
    pl_poly_engine_note_off(e, 64);
    pl_poly_engine_note_off(e, 67);
    process_blocks(e, 12, capture, PP_CAP_SAMPLES, &pos);

    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 65, 100);
    pl_poly_engine_note_on(e, 69, 100);
    process_blocks(e, 80, capture, PP_CAP_SAMPLES, &pos);
}

static int test_pp5(void)
{
    static float runA[PP_CAP_SAMPLES];
    static float runB[PP_CAP_SAMPLES];
    PL_PolyEngine* a;
    PL_PolyEngine* b;
    int violations = -1;
    int same;

    memset(runA, 0, sizeof(runA));
    memset(runB, 0, sizeof(runB));

    a = make_engine(PL_VOICE_MOTOR_VOCODER, PL_PORTAMENTO_LEGATO, 80.0f);
    b = make_engine(PL_VOICE_MOTOR_VOCODER, PL_PORTAMENTO_LEGATO, 80.0f);
    if (a == NULL || b == NULL) {
        pl_poly_engine_destroy(&a);
        pl_poly_engine_destroy(&b);
        return 1;
    }

    /* Lauf A: kompletter Audio-Pfad inkl. Noten-Events unter dem RT-Guard. */
    g_phase = 0.0f;
    pl_rt_guard_reset();
    pl_rt_guard_enter("poly portamento scenario");
    run_scenario(a, runA);
    pl_rt_guard_exit();
    violations = pl_rt_guard_violation_count();

    /* Lauf B: identisch, ohne Guard -> byte-identisch. */
    g_phase = 0.0f;
    run_scenario(b, runB);

    same = (memcmp(runA, runB, sizeof(runA)) == 0);
    pl_poly_engine_destroy(&a);
    pl_poly_engine_destroy(&b);

    {
        char buf[220];
        int ok = same && violations == 0;
        snprintf(buf, sizeof(buf),
                 "Determinismus=%s, RT-Verstoesse=%d",
                 same ? "byte-identisch" : "ABWEICHUNG", violations);
        return report("PP5", ok, buf);
    }
}

/* ------------------------------------------------------------------ */
/* PP6: Humanize + Glide (kein Snap durch Humanize/Vibrato)           */
/* ------------------------------------------------------------------ */

static void set_humanize(PL_PolyEngine* e, float amount, float detuneCt,
                         float scoop)
{
    PL_HumanizeParams hp;
    hp.amount      = amount;
    hp.timingMs    = 12.0f;
    hp.detuneCents = detuneCt;
    hp.scoop       = scoop;
    hp.dynamics    = 0.3f;
    hp.formantSpreadPct = 0.0f;
    hp.retriggerMs = 0.0f;
    hp.voiceCharacterPct = 0.0f;
    pl_poly_engine_set_humanize(e, &hp);
}

static float telemetry_for(PL_PolyEngine* e, int note)
{
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (pl_poly_engine_voice_note(e, v) == note)
            return pl_poly_engine_voice_factor(e, v);
    }
    return -1.0f;
}

static double semis_between(float from, float to)
{
    if (!(from > 0.0f) || !(to > 0.0f))
        return 0.0;
    return 12.0 * log2((double)to / (double)from);
}

static int test_pp6_path(int monoPath, const char* label)
{
    PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER,
                                   PL_PORTAMENTO_ALWAYS, 1000.0f);
    const float start = note_factor(60);
    const float target = note_factor(67);
    float fEarly, fMid, fEnd;
    int ok = 0;

    if (e == NULL)
        return 1;
    set_humanize(e, 1.0f, 15.0f, 0.5f);

    g_phase = 0.0f;
    trigger_note(e, 60, monoPath);
    process_ms(e, 300.0f);

    trigger_note(e, 67, monoPath);
    process_blocks(e, 1, NULL, 0, NULL);      /* ~2,7 ms */
    fEarly = factor_of(e, 67);
    process_ms(e, 150.0f);
    fMid = factor_of(e, 67);
    /* glideMs ist eine Zeitkonstante: nach 1 s sind ~63 % erreicht, erst
     * nach mehreren Sekunden steht der Ton am Ziel. */
    process_ms(e, 5000.0f);
    fEnd = factor_of(e, 67);
    pl_poly_engine_destroy(&e);

    /* Kein Ein-Block-Snap: frueh weit vom Ziel; Mitte deutlich zwischen
     * Start und Ziel; Ende am Ziel (Humanize-Detune bleibt aktiv). */
    ok = (fEarly > 0.0f)
      && (fabsf(fEarly - target) > 0.02f)
      && (semis_between(start, fMid) > 0.5)
      && (semis_between(start, fMid) < 6.0)
      && (fabsf(fEnd - target) < 0.03f);

    {
        char buf[260];
        snprintf(buf, sizeof(buf),
                 "%s (Humanize 100 %%): Start %.4f, frueh %.4f, 150 ms %.4f "
                 "(%.2f st), Ende %.4f (Ziel %.4f)",
                 label, (double)start, (double)fEarly, (double)fMid,
                 semis_between(start, fMid), (double)fEnd, (double)target);
        return report("PP6", ok, buf);
    }
}

static int test_pp6(void)
{
    int failures = 0;
    failures += test_pp6_path(0, "Poly/Note-On");
    failures += test_pp6_path(1, "Mono/Takeover");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP7: Always nach 2,5 s Pause inkl. Vocal-Pause (alle Motoren)      */
/* ------------------------------------------------------------------ */

/* MIDI Mono ist monophon: nach der Pause wird der EINE letzte Ton (G4) zum
 * Startpunkt des Glides auf A4. */
static int pp7_mono_case(int motor, const char* motorName)
{
    PL_PolyEngine* e = make_engine(motor, PL_PORTAMENTO_ALWAYS, 1500.0f);
    const float start = note_factor(67);
    const float target = note_factor(69);
    float f0, f1, fend;
    int ok = 0;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    pl_poly_engine_set_portamento_mode(e, PL_PORTAMENTO_OFF);
    trigger_note(e, 67, 1);
    process_ms(e, 400.0f);
    pl_poly_engine_note_off(e, 67);

    pl_poly_engine_set_detected_f0(e, 440.0f, 0);
    process_ms(e, 2500.0f);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);

    pl_poly_engine_set_portamento_mode(e, PL_PORTAMENTO_ALWAYS);
    trigger_note(e, 69, 1);

    f0 = factor_of(e, 69);
    process_ms(e, 500.0f);
    f1 = factor_of(e, 69);
    process_ms(e, 4000.0f);
    fend = factor_of(e, 69);
    pl_poly_engine_destroy(&e);

    ok = (f0 > 0.0f && fabsf(f0 - start) < 0.02f)
      && (semis_between(start, f1) > 0.05)
      && (semis_between(start, f1) < 1.95)
      && (fabsf(fend - target) < 0.03f);

    {
        char buf[300];
        snprintf(buf, sizeof(buf),
                 "%s (Mono): G4 %.4f -> %.4f -> %.4f (Soll %.4f -> %.4f)",
                 motorName, (double)f0, (double)f1, (double)fend,
                 (double)start, (double)target);
        return report("PP7", ok, buf);
    }
}

static int pp7_case(int motor, const char* motorName, int monoPath)
{
    PL_PolyEngine* e;
    const float startF = note_factor(64);
    const float targetF = note_factor(65);
    const float startA = note_factor(67);
    const float targetA = note_factor(69);
    float fF0, fA0, fF1, fA1, fFend, fAend;
    int ok = 0;

    if (monoPath)
        return pp7_mono_case(motor, motorName);

    e = make_engine(motor, PL_PORTAMENTO_ALWAYS, 1500.0f);
    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    /* Erster Akkord ohne Portamento, damit er exakt einschwingt. */
    pl_poly_engine_set_portamento_mode(e, PL_PORTAMENTO_OFF);
    trigger_note(e, 60, monoPath);
    trigger_note(e, 64, monoPath);
    trigger_note(e, 67, monoPath);
    process_ms(e, 400.0f);

    pl_poly_engine_note_off(e, 60);
    pl_poly_engine_note_off(e, 64);
    pl_poly_engine_note_off(e, 67);

    /* 2,5 s Pause inklusive stimmlosem Abschnitt und Re-Onset (attackSnap). */
    pl_poly_engine_set_detected_f0(e, 440.0f, 0);
    process_ms(e, 2500.0f);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);

    pl_poly_engine_set_portamento_mode(e, PL_PORTAMENTO_ALWAYS);
    trigger_note(e, 60, monoPath);
    trigger_note(e, 65, monoPath);
    trigger_note(e, 69, monoPath);

    fF0 = factor_of(e, 65);
    fA0 = factor_of(e, 69);

    process_ms(e, 500.0f);
    fF1 = factor_of(e, 65);
    fA1 = factor_of(e, 69);

    process_ms(e, 4000.0f);
    fFend = factor_of(e, 65);
    fAend = factor_of(e, 69);
    pl_poly_engine_destroy(&e);

    ok = (fF0 > 0.0f && fabsf(fF0 - startF) < 0.02f)
      && (fA0 > 0.0f && fabsf(fA0 - startA) < 0.02f)
      && (semis_between(startF, fF1) > 0.05)
      && (semis_between(startF, fF1) < 0.95)
      && (semis_between(startA, fA1) > 0.05)
      && (semis_between(startA, fA1) < 1.95)
      && (fabsf(fFend - targetF) < 0.03f)
      && (fabsf(fAend - targetA) < 0.03f);

    {
        char buf[320];
        snprintf(buf, sizeof(buf),
                 "%s (%s): F %.4f->%.4f->%.4f (Soll %.4f->%.4f), "
                 "A %.4f->%.4f->%.4f (Soll %.4f->%.4f)",
                 motorName, monoPath ? "Mono" : "Poly",
                 (double)fF0, (double)fF1, (double)fFend,
                 (double)startF, (double)targetF,
                 (double)fA0, (double)fA1, (double)fAend,
                 (double)startA, (double)targetA);
        return report("PP7", ok, buf);
    }
}

static int test_pp7(void)
{
    int failures = 0;
    failures += pp7_case(PL_VOICE_MOTOR_VOCODER, "Vocoder", 0);
    failures += pp7_case(PL_VOICE_MOTOR_WSOLA, "WSOLA", 0);
    failures += pp7_case(PL_VOICE_MOTOR_PSOLA, "PSOLA", 0);
    failures += pp7_case(PL_VOICE_MOTOR_VOCODER, "Vocoder", 1);
    failures += pp7_case(PL_VOICE_MOTOR_WSOLA, "WSOLA", 1);
    failures += pp7_case(PL_VOICE_MOTOR_PSOLA, "PSOLA", 1);
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP8: Piano-Roll-Telemetrie zeigt den Zwischenwert, nicht das Ziel  */
/* ------------------------------------------------------------------ */

static int test_pp8(void)
{
    PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER,
                                   PL_PORTAMENTO_ALWAYS, 1000.0f);
    const float start = note_factor(60);
    const float target = note_factor(67);
    float f, progress;
    int ok = 0;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    pl_poly_engine_note_on(e, 60, 100);
    process_ms(e, 300.0f);

    pl_poly_engine_note_on(e, 67, 100);
    process_ms(e, 700.0f);

    f = telemetry_for(e, 67);
    pl_poly_engine_destroy(&e);

    progress = (semis_between(start, target) > 0.0)
        ? semis_between(start, f) / semis_between(start, target) : 0.0;
    ok = (f > 0.0f)
      && (f > start + 0.01f)
      && (f < target - 0.01f)
      && (progress > 0.25 && progress < 0.75);

    {
        char buf[240];
        snprintf(buf, sizeof(buf),
                 "Telemetrie-Faktor %.4f (Start %.4f, Ziel %.4f, "
                 "Fortschritt %.0f %%)",
                 (double)f, (double)start, (double)target,
                 progress * 100.0);
        return report("PP8", ok, buf);
    }
}

/* ------------------------------------------------------------------ */
/* PP9: Screenshot-Reproducer (Target Note, Humanize, Glide, Unison)  */
/* ------------------------------------------------------------------ */

/* Engine mit Detektor-Referenz (Target Note), optional Unison. */
static PL_PolyEngine* make_engine_det(int motor, int portamento, float glideMs,
                                      int unisonMode, int maxVoices)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;
    pl_poly_engine_set_motor(e, motor);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_max_voices(e, maxVoices);
    pl_poly_engine_set_glide_ms(e, glideMs);
    pl_poly_engine_set_portamento_mode(e, portamento);
    pl_poly_engine_set_unison_mode(e, unisonMode, 0);
    pl_poly_engine_prepare(e, (double)PP_SR, 2, PP_MAX_BLOCK);
    return e;
}

/* Wartet blockweise, bis die Stimme einer Note nicht mehr PRIMING ist
 * (stummer Vorlauf des Motors), hoechstens maxBlocks. */
static void process_until_active(PL_PolyEngine* e, int note, int maxBlocks)
{
    int b;
    for (b = 0; b < maxBlocks; ++b) {
        int v, active = 0;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            if (pl_poly_engine_voice_note(e, v) == note
                && pl_poly_engine_voice_state(e, v) == PL_VOICE_ACTIVE) {
                active = 1;
                break;
            }
        }
        if (active)
            return;
        process_blocks(e, 1, NULL, 0, NULL);
    }
}

/* Halbton-Lage, die ein gegebener Faktor bei aktueller detF0 erzeugt. */
static double midi_of_factor(float factor, double f0)
{
    if (!(factor > 0.0f) || !(f0 > 0.0))
        return -1.0;
    return 69.0 + 12.0 * log2((double)factor * f0 / 440.0);
}

/* Misst ueber alle klingenden Stimmen einer Note den groessten Abstand zum
 * Soll-Faktor fn/f0 und den kleinsten Abstand zu 1.0. */
static int measure_note(PL_PolyEngine* e, int note, double f0,
                        float* maxErr, float* minDistToOne)
{
    const double fn = 440.0 * exp2(((double)note - 69.0) / 12.0);
    const float target = (float)(fn / f0);
    int v, found = 0;

    *maxErr = 0.0f;
    *minDistToOne = 1.0e9f;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        float f, d;
        if (pl_poly_engine_voice_note(e, v) != note)
            continue;
        if (pl_poly_engine_voice_state(e, v) == PL_VOICE_IDLE
            || pl_poly_engine_voice_state(e, v) == PL_VOICE_STEALING)
            continue;
        f = pl_poly_engine_voice_factor(e, v);
        if (!(f > 0.0f))
            continue;
        found = 1;
        d = fabsf(f - target);
        if (d > *maxErr)
            *maxErr = d;
        d = fabsf(f - 1.0f);
        if (d < *minDistToOne)
            *minDistToOne = d;
    }
    return found;
}

static int pp9_case(int motor, const char* motorName)
{
    PL_PolyEngine* e = make_engine_det(motor, PL_PORTAMENTO_ALWAYS, 481.0f,
                                       PL_UNISON_3X, 12);
    static const int chord[3] = { 48, 51, 55 }; /* C3, D#3, G3 */
    float worstOn = 0.0f, worstHold = 0.0f, worstRe = 0.0f;
    float nearestOneOn = 1.0e9f;
    int ok = 1, i;

    if (e == NULL)
        return 1;
    set_humanize(e, 0.65f, 15.0f, 0.35f);

    g_phase = 0.0f;
    pl_poly_engine_set_detected_f0(e, 0.0f, 0);
    for (i = 0; i < 3; ++i)
        pl_poly_engine_note_on(e, chord[i], 100);
    /* Der Akkord steht, der Sänger schweigt. Portamento Always paart die
     * ersten Akkordtoene untereinander; mit 481 ms Zeitkonstante braucht das
     * ~8 Tau, bis die Lage exakt einrastet (sonst misst man in Schritt 1
     * noch den akkordinternen Glide statt des Vocal-Ansatzes). */
    process_ms(e, 6000.0f);

    /* 1) Ansatz auf B3: EIN Block muss bereits am Ziel sein. */
    pl_poly_engine_set_detected_f0(e, 246.94f, 1);
    process_blocks(e, 1, NULL, 0, NULL);
    for (i = 0; i < 3; ++i) {
        float err = 0.0f, dOne = 0.0f;
        if (!measure_note(e, chord[i], 246.94, &err, &dOne)) {
            ok = 0;
            continue;
        }
        if (err > worstOn)
            worstOn = err;
        if (dOne < nearestOneOn)
            nearestOneOn = dOne;
    }
    /* Kein Voice naeher als 0.10 am Ziel -> 1.0 (Roh-Tonhoehe) ist bei
     * allen drei Zielen automatisch ausgeschlossen. */
    ok = ok && (worstOn <= 0.10f);

    /* 2) Stimmlose Pause (300 ms): Faktor HALTEN, nicht Richtung 1.0 driften. */
    pl_poly_engine_set_detected_f0(e, 0.0f, 0);
    process_ms(e, 300.0f);
    for (i = 0; i < 3; ++i) {
        float err = 0.0f, dOne = 0.0f;
        if (!measure_note(e, chord[i], 246.94, &err, &dOne)) {
            ok = 0;
            continue;
        }
        if (err > worstHold)
            worstHold = err;
        (void)dOne;
    }
    ok = ok && (worstHold <= 0.10f);

    /* 3) Re-Attack auf A3: wieder EIN Block, kein Abwaerts-Swoop. */
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    process_blocks(e, 1, NULL, 0, NULL);
    for (i = 0; i < 3; ++i) {
        float err = 0.0f, dOne = 0.0f;
        if (!measure_note(e, chord[i], 220.0, &err, &dOne)) {
            ok = 0;
            continue;
        }
        if (err > worstRe)
            worstRe = err;
        (void)dOne;
    }
    ok = ok && (worstRe <= 0.10f);
    pl_poly_engine_destroy(&e);

    {
        char buf[320];
        snprintf(buf, sizeof(buf),
                 "%s: B3-Ansatz max %.3f (%s), Pause max %.3f, A3-Re-Attack "
                 "max %.3f, naechster 1.0-Wert %.3f",
                 motorName, (double)worstOn,
                 (nearestOneOn > 0.20f) ? "nicht 1.0" : "NAHE 1.0",
                 (double)worstHold, (double)worstRe, (double)nearestOneOn);
        return report("PP9", ok, buf);
    }
}

static int test_pp9(void)
{
    int failures = 0;
    failures += pp9_case(PL_VOICE_MOTOR_VOCODER, "Vocoder");
    failures += pp9_case(PL_VOICE_MOTOR_WSOLA, "WSOLA");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP10: Glide entkoppelt von Live-detF0 (Target Note)                */
/* ------------------------------------------------------------------ */

static int pp10_case(float humanize, const char* label)
{
    PL_PolyEngine* e = make_engine_det(PL_VOICE_MOTOR_VOCODER,
                                       PL_PORTAMENTO_ALWAYS, 1000.0f,
                                       PL_UNISON_OFF, 8);
    const int note = 48; /* C3 */
    float fBefore, fAfter;
    double mBefore, mAfter, errCt;
    const double tolCt = (humanize > 0.0f) ? 30.0 : 2.0;
    int ok = 0;

    if (e == NULL)
        return 1;
    if (humanize > 0.0f)
        set_humanize(e, humanize, 15.0f, 0.35f);

    g_phase = 0.0f;
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    pl_poly_engine_note_on(e, note, 100);
    process_ms(e, 100.0f);

    fBefore = factor_of(e, note);
    pl_poly_engine_set_detected_f0(e, 330.0f, 1);
    process_blocks(e, 1, NULL, 0, NULL);   /* ~2,7 ms */
    fAfter = factor_of(e, note);

    mBefore = midi_of_factor(fBefore, 220.0);
    mAfter  = midi_of_factor(fAfter, 330.0);
    errCt   = fabs(mAfter - 48.0) * 100.0;

    ok = (fBefore > 0.0f) && (fAfter > 0.0f)
      && (fabs(mBefore - 48.0) < 0.15)
      && (errCt < tolCt);
    pl_poly_engine_destroy(&e);

    {
        char buf[300];
        snprintf(buf, sizeof(buf),
                 "%s: vorher %.4f (%.1f ct vom Ziel), nach Sprung 220->330 Hz "
                 "%.4f (%.2f ct Abweichung, Toleranz %.0f ct)",
                 label, (double)fBefore, fabs(mBefore - 48.0) * 100.0,
                 (double)fAfter, errCt, tolCt);
        return report("PP10", ok, buf);
    }
}

static int test_pp10(void)
{
    int failures = 0;
    failures += pp10_case(0.0f, "Humanize 0 %");
    failures += pp10_case(0.65f, "Humanize 65 %");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP11: Echtes MIDI-Portamento gleitet weiterhin ueber Glide-Zeit    */
/* ------------------------------------------------------------------ */

static int test_pp11(void)
{
    PL_PolyEngine* e = make_engine_det(PL_VOICE_MOTOR_VOCODER,
                                       PL_PORTAMENTO_ALWAYS, 500.0f,
                                       PL_UNISON_OFF, 8);
    float f0, fMid, fEnd;
    double m0, mMid, mEnd;
    int ok = 0;

    if (e == NULL)
        return 1;
    set_humanize(e, 0.65f, 15.0f, 0.35f);

    g_phase = 0.0f;
    /* Erster Akkord ohne Portamento (wie PP7), damit E3 exakt auf 52 steht
     * und der anschliessende Glide messbar bei E3 startet; erst der Wechsel
     * laeuft mit Portamento Always. */
    pl_poly_engine_set_portamento_mode(e, PL_PORTAMENTO_OFF);
    pl_poly_engine_set_detected_f0(e, 246.94f, 1);
    pl_poly_engine_note_on(e, 48, 100);    /* C3 */
    pl_poly_engine_note_on(e, 52, 100);    /* E3 */
    pl_poly_engine_note_on(e, 55, 100);    /* G3 */
    process_ms(e, 200.0f);

    pl_poly_engine_note_off(e, 48);
    pl_poly_engine_note_off(e, 52);
    pl_poly_engine_note_off(e, 55);
    process_ms(e, 30.0f);

    pl_poly_engine_set_portamento_mode(e, PL_PORTAMENTO_ALWAYS);
    pl_poly_engine_note_on(e, 53, 100);    /* F3, Startpunkt E3 (52) */
    pl_poly_engine_note_on(e, 57, 100);    /* A3 */
    pl_poly_engine_note_on(e, 60, 100);    /* C4 */

    f0 = factor_of(e, 53);
    m0 = midi_of_factor(f0, 246.94);

    /* Der stumme Priming-Vorlauf darf den hoerbaren Glide nicht verbrauchen;
     * die 150-ms-Marke gilt daher ab dem ersten klingenden Block. */
    process_until_active(e, 53, 60);
    process_ms(e, 75.0f);
    /* Sänger bewegt sich mitten im Glide: Kompensation muss folgen. */
    pl_poly_engine_set_detected_f0(e, 261.63f, 1);
    process_ms(e, 75.0f);
    fMid = factor_of(e, 53);
    mMid = midi_of_factor(fMid, 261.63);

    process_ms(e, 4000.0f);
    fEnd = factor_of(e, 53);
    mEnd = midi_of_factor(fEnd, 261.63);
    pl_poly_engine_destroy(&e);

    ok = (f0 > 0.0f) && (fMid > 0.0f) && (fEnd > 0.0f)
      && (fabs(m0 - 52.0) < 0.15)
      && (mMid > 52.10) && (mMid < 53.0)
      && (fabs(mEnd - 53.0) < 0.20);

    {
        char buf[320];
        snprintf(buf, sizeof(buf),
                 "F3: Start %.2f (Soll ~52), 150 ms %.2f, Ende %.2f "
                 "(Soll 53, live detF0 261,63 Hz)",
                 m0, mMid, mEnd);
        return report("PP11", ok, buf);
    }
}

/* ------------------------------------------------------------------ */
/* PP12: Same-Chord-Sibling-Fix (kein Selbst-Glide im Akkord)          */
/* ------------------------------------------------------------------ */

/* Engine mit FIXED_A4-Referenz und optionalem Unison. */
static PL_PolyEngine* make_engine_uni(int portamento, float glideMs,
                                      int unisonMode, int maxVoices)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;
    pl_poly_engine_set_motor(e, PL_VOICE_MOTOR_VOCODER);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_fixed_reference_note(e, PP_NOTE_A4);
    pl_poly_engine_set_max_voices(e, maxVoices);
    pl_poly_engine_set_glide_ms(e, glideMs);
    pl_poly_engine_set_portamento_mode(e, portamento);
    pl_poly_engine_set_unison_mode(e, unisonMode, 0);
    pl_poly_engine_prepare(e, (double)PP_SR, 2, PP_MAX_BLOCK);
    return e;
}

static int pp12_far(float f, float target)
{
    return (f > 0.0f) && (fabsf(f - target) > 2.0e-3f);
}

static int pp12_unison_case(int unisonMode, const char* label, int afterPause)
{
    PL_PolyEngine* e = make_engine_uni(PL_PORTAMENTO_LEGATO, 500.0f,
                                       unisonMode, 12);
    const int notes[3] = { 48, 52, 55 };
    int k, ok = 1;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    if (afterPause) {
        /* Alter Akkord, dann 300 ms Pause (> Legato-Fenster 150 ms). */
        pl_poly_engine_note_on(e, 48, 100);
        pl_poly_engine_note_on(e, 52, 100);
        pl_poly_engine_note_on(e, 55, 100);
        process_ms(e, 300.0f);
        pl_poly_engine_note_off(e, 48);
        pl_poly_engine_note_off(e, 52);
        pl_poly_engine_note_off(e, 55);
        process_ms(e, 300.0f);
    }

    /* Neuer Akkord gestaffelt (0/10/20 ms): Geschwister duerfen einander
     * NICHT als Portamento-Quelle nutzen -> alle drei stehen auf dem Ziel. */
    pl_poly_engine_note_on(e, notes[0], 100);
    process_ms(e, 10.0f);
    pl_poly_engine_note_on(e, notes[1], 100);
    process_ms(e, 10.0f);
    pl_poly_engine_note_on(e, notes[2], 100);

    for (k = 0; k < 3; ++k) {
        const float f = factor_of(e, notes[k]);
        if (pp12_far(f, note_factor(notes[k])))
            ok = 0;
    }
    pl_poly_engine_destroy(&e);

    {
        char buf[200];
        snprintf(buf, sizeof(buf),
                 "%s %s: Akkord C-E-G sofort auf Ziel (%s)",
                 label, afterPause ? "nach 300 ms Pause" : "kalt",
                 ok ? "kein Selbst-Glide" : "SELBST-GLIDE!");
        return report("PP12", ok, buf);
    }
}

static int pp12_held_bass_case(int unisonMode, const char* label)
{
    PL_PolyEngine* e = make_engine_uni(PL_PORTAMENTO_LEGATO, 500.0f,
                                       unisonMode, 12);
    float fStart, fMid;
    int ok = 1;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    pl_poly_engine_note_on(e, 48, 100);   /* C3 halten */
    process_ms(e, 200.0f);                /* >= 40 ms -> echte Quelle */

    pl_poly_engine_note_on(e, 52, 100);   /* E3 legato dazu */
    fStart = factor_of(e, 52);
    process_ms(e, 300.0f);
    fMid = factor_of(e, 52);
    pl_poly_engine_destroy(&e);

    /* E3 startet sauber auf C3 und gleitet dann Richtung Ziel. */
    ok = (fStart > 0.0f) && (fabsf(fStart - note_factor(48)) < 5.0e-3f)
      && (fMid > note_factor(48) + 1.0e-3f)
      && (fMid < note_factor(52) - 1.0e-3f);

    {
        char buf[200];
        snprintf(buf, sizeof(buf),
                 "%s: E3 Start %.4f (C3 %.4f), 300 ms %.4f (Ziel %.4f)",
                 label, (double)fStart, (double)note_factor(48),
                 (double)fMid, (double)note_factor(52));
        return report("PP12", ok, buf);
    }
}

static int test_pp12(void)
{
    int failures = 0;
    failures += pp12_unison_case(PL_UNISON_OFF, "Unison Off", 0);
    failures += pp12_unison_case(PL_UNISON_3X, "Unison 3x", 0);
    failures += pp12_unison_case(PL_UNISON_OFF, "Unison Off", 1);
    failures += pp12_unison_case(PL_UNISON_3X, "Unison 3x", 1);
    failures += pp12_held_bass_case(PL_UNISON_OFF, "Held Bass Off");
    failures += pp12_held_bass_case(PL_UNISON_3X, "Held Bass 3x");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP13: Kontinuierliches Legato-Fenster (Off/Overlap/50/300/Always)   */
/* ------------------------------------------------------------------ */

static int pp13_expect_glide(int mode, int overlap, float gapMs)
{
    if (mode < 0)
        return 0;                   /* Off: nie */
    if (overlap)
        return 1;                   /* echte Ueberlappung: glide */
    if (mode == 0)
        return 0;                   /* Overlap nach Loslassen: snap */
    if (mode >= 501)
        return 1;                   /* Always */
    return (gapMs <= (float)mode) ? 1 : 0;
}

static int pp13_case(int mode, int monoPath, float gapMs, int overlap,
                     const char* label)
{
    PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER, mode, 500.0f);
    const float target = note_factor(67);
    const float start = note_factor(60);
    const int expectGlide = pp13_expect_glide(mode, overlap, gapMs);
    float f;
    int ok = 1;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    trigger_note(e, 60, monoPath);
    process_ms(e, 200.0f);              /* Altnote > 40 ms (echte Quelle) */

    if (!overlap) {
        pl_poly_engine_note_off(e, 60);
        process_ms(e, gapMs);
    }
    trigger_note(e, 67, monoPath);
    process_ms(e, 450.0f);
    f = factor_of(e, 67);
    pl_poly_engine_destroy(&e);

    if (expectGlide)
        ok = (f > start + 1.0e-3f) && (f < target - 1.0e-3f);
    else
        ok = (f > 0.0f) && (fabsf(f - target) < 2.0e-2f);

    {
        char buf[240];
        snprintf(buf, sizeof(buf),
                 "%s %s: %s %.4f (Start %.4f, Ziel %.4f, %s)",
                 label, monoPath ? "Mono" : "Poly",
                 expectGlide ? "Glide" : "Snap",
                 (double)f, (double)start, (double)target,
                 overlap ? "Overlap" : "Gap");
        return report("PP13", ok, buf);
    }
}

static int test_pp13(void)
{
    int failures = 0;

    /* MIDI Poly: alle Modi und Luecken inkl. echter 0-ms-Ueberlappung. */
    failures += pp13_case(PL_PORTAMENTO_OFF, 0, 0.0f, 1, "Off");
    failures += pp13_case(PL_PORTAMENTO_OFF, 0, 30.0f, 0, "Off");
    failures += pp13_case(PL_PORTAMENTO_OVERLAP, 0, 0.0f, 1, "Overlap");
    failures += pp13_case(PL_PORTAMENTO_OVERLAP, 0, 30.0f, 0, "Overlap");
    failures += pp13_case(50, 0, 30.0f, 0, "Legato 50");
    failures += pp13_case(50, 0, 100.0f, 0, "Legato 50");
    failures += pp13_case(300, 0, 100.0f, 0, "Legato 300");
    failures += pp13_case(300, 0, 400.0f, 0, "Legato 300");
    failures += pp13_case(PL_PORTAMENTO_ALWAYS, 0, 400.0f, 0, "Always");

    /* MIDI Mono: Overlap (0 ms) in beiden Pfaden + kontinuierliches Fenster. */
    failures += pp13_case(PL_PORTAMENTO_OVERLAP, 1, 0.0f, 1, "Overlap");
    failures += pp13_case(PL_PORTAMENTO_OVERLAP, 1, 30.0f, 0, "Overlap");
    failures += pp13_case(PL_PORTAMENTO_OFF, 1, 30.0f, 0, "Off");
    failures += pp13_case(50, 1, 30.0f, 0, "Legato 50");
    failures += pp13_case(50, 1, 100.0f, 0, "Legato 50");
    failures += pp13_case(300, 1, 100.0f, 0, "Legato 300");
    failures += pp13_case(300, 1, 400.0f, 0, "Legato 300");
    failures += pp13_case(PL_PORTAMENTO_ALWAYS, 1, 400.0f, 0, "Always");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP14: MIDI-Chord-Akkordpause zaehlt wie eine Stimmpause            */
/* ------------------------------------------------------------------ */

#define PP14_BLK 256

static void pp14_sine(float* buf, int n, float freq, double* phase)
{
    int i;
    for (i = 0; i < n; ++i) {
        *phase += 2.0 * PP_PI * (double)freq / (double)PP_SR;
        if (*phase > 2.0 * PP_PI)
            *phase -= 2.0 * PP_PI;
        buf[i] = 0.25f * (float)sin(*phase);
    }
}

static void pp14_ev(PL_MidiInEvent* ev, int type, int note)
{
    memset(ev, 0, sizeof(*ev));
    ev->type = type;
    ev->channel = 1;
    ev->note = note;
    ev->velocity = (type == PL_MIDIIN_NOTE_ON) ? 100 : 0;
}

/* Rueckgabe 1 = Messung gelungen. offBlocks = Akkordpause in Bloecken
 * (5.33 ms @ 48 kHz). */
static int pp14_run(int portamento, int offBlocks, float* fBefore,
                    float* fCommit, float* fLate)
{
    PL_Instance* s;
    PL_ParamBlock b;
    PL_MidiInEvent onC[3] = {0}, offC[3] = {0}, onF[3] = {0};

    PL_UiState ui;
    float in[PP14_BLK], o0[PP14_BLK], o1[PP14_BLK];
    const float* ip[2];
    float* op[2];
    double phase = 0.0;
    int i, block;
    static float inR[PP14_BLK];

    if (fBefore == NULL || fCommit == NULL || fLate == NULL)
        return 0;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b.value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b.generation = 0;
    b.value[PL_PARAM_PITCH_SOURCE] = 5.0f;           /* MIDI Chord */
    b.value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_TRIAD_CLOSE;
    b.value[PL_PARAM_HARMONY_TRACK] = 100.0f;
    b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 0.0f;     /* Chord Hold = Off */
    b.value[PL_PARAM_GLIDE_MS] = 500.0f;
    b.value[PL_PARAM_PORTAMENTO_MODE] = (float)portamento;
    b.value[PL_PARAM_A4] = 440.0f;
    b.value[PL_PARAM_MAX_VOICES] = 8.0f;

    s = pl_instance_create();
    if (s == NULL)
        return 0;
    if (pl_instance_prepare(s, PP_SR, PP14_BLK, 2, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return 0;
    }

    pp14_ev(&onC[0], PL_MIDIIN_NOTE_ON, 60);
    pp14_ev(&onC[1], PL_MIDIIN_NOTE_ON, 64);
    pp14_ev(&onC[2], PL_MIDIIN_NOTE_ON, 67);
    pp14_ev(&offC[0], PL_MIDIIN_NOTE_OFF, 60);
    pp14_ev(&offC[1], PL_MIDIIN_NOTE_OFF, 64);
    pp14_ev(&offC[2], PL_MIDIIN_NOTE_OFF, 67);
    pp14_ev(&onF[0], PL_MIDIIN_NOTE_ON, 65);
    pp14_ev(&onF[1], PL_MIDIIN_NOTE_ON, 69);
    pp14_ev(&onF[2], PL_MIDIIN_NOTE_ON, 72);

    ip[0] = in; ip[1] = inR;
    op[0] = o0; op[1] = o1;

    /* Phase A: C-Dur halten, C4 singen. */
    for (block = 0; block < 80; ++block) {
        pp14_sine(in, PP14_BLK, 261.625565f, &phase);
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, ip, op, 2, 2, PP14_BLK,
                            (block < 10) ? onC : NULL,
                            (block < 10) ? 3 : 0, NULL, 0, NULL);
    }
    pl_instance_get_ui(s, &ui);
    *fBefore = ui.voiceFactor[0];

    /* Phase B: Tasten loslassen, weiter C4 singen -> Akkordpause waechst. */
    pp14_sine(in, PP14_BLK, 261.625565f, &phase);
    pl_instance_begin_block(s, &b);
    pl_instance_process(s, ip, op, 2, 2, PP14_BLK, offC, 3, NULL, 0, NULL);
    for (block = 1; block < offBlocks; ++block) {
        pp14_sine(in, PP14_BLK, 261.625565f, &phase);
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, ip, op, 2, 2, PP14_BLK, NULL, 0, NULL, 0, NULL);
    }

    /* Phase C: F-Dur spielen, WEITER C4 singen. Nur so unterscheiden sich die
     * Harmonie-Faktoren von C-Dur (transponierter Akkord + Melodie ergaebe
     * sonst identische Intervalle). */
    for (block = 0; block < 40; ++block) {
        pp14_sine(in, PP14_BLK, 261.625565f, &phase);
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, ip, op, 2, 2, PP14_BLK,
                            (block < 10) ? onF : NULL,
                            (block < 10) ? 3 : 0, NULL, 0, NULL);
    }
    pl_instance_get_ui(s, &ui);
    *fCommit = ui.voiceFactor[0];

    for (block = 0; block < 300; ++block) {
        pp14_sine(in, PP14_BLK, 261.625565f, &phase);
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, ip, op, 2, 2, PP14_BLK, NULL, 0, NULL, 0, NULL);
    }
    pl_instance_get_ui(s, &ui);
    *fLate = ui.voiceFactor[0];

    pl_instance_destroy(&s);
    return (*fBefore > 0.0f && *fCommit > 0.0f && *fLate > 0.0f) ? 1 : 0;
}

static int pp14_case(int portamento, int offBlocks, int expectGlide,
                     const char* label)
{
    float before = 0.0f, commit = 0.0f, late = 0.0f;
    int ok, result;

    result = pp14_run(portamento, offBlocks, &before, &commit, &late);
    ok = result;
    if (result) {
        if (expectGlide) {
            ok = (fabs((double)commit - (double)late) > 0.005)
              && (fabs((double)commit - (double)before) > 0.005);
        } else {
            ok = (fabs((double)commit - (double)late) < 0.005)
              && (fabs((double)late - (double)before) > 0.01);
        }
    }

    {
        char buf[260];
        snprintf(buf, sizeof(buf),
                 "%s: %s before %.4f, 213 ms %.4f, late %.4f (run=%d)",
                 label, expectGlide ? "Glide" : "Snap",
                 (double)before, (double)commit, (double)late, result);
        return report("PP14", ok, buf);
    }
}

static int test_pp14(void)
{
    int failures = 0;
    /* 5.33 ms/Block: 250 ms ~ 47 Bloecke, 30 ms ~ 6 Bloecke. */
    failures += pp14_case(100, 47, 0, "Chord 100 ms, 250 ms Pause");
    failures += pp14_case(100, 6, 1, "Chord 100 ms, 30 ms Pause");
    failures += pp14_case(PL_PORTAMENTO_ALWAYS, 47, 1, "Chord Always, 250 ms");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP15: Latest-Release-Cluster-Filter (keine recent[]-Geister)        */
/* ------------------------------------------------------------------ */

static void pp15_chord_on(PL_PolyEngine* e, const int* notes, int n)
{
    int k;
    for (k = 0; k < n; ++k) {
        pl_poly_engine_note_on(e, notes[k], 100);
        if (k + 1 < n)
            process_ms(e, 5.0f);       /* Staffelung < 40 ms */
    }
}

static void pp15_chord_off(PL_PolyEngine* e, const int* notes, int n)
{
    int k;
    for (k = 0; k < n; ++k)
        pl_poly_engine_note_off(e, notes[k]);
}

static double pp15_dist_from_target(float f, int note)
{
    return fabs(semis_between(f, note_factor(note)));
}

/* PP15a: 4-Akkord-Schleife C-E-G -> F-A-C -> G-B-D -> C-E-G (2 Durchlaeufe)
 * in Always, Glide 775 ms, Unison 2x, WSOLA + Target Note. Beim Rueckweg
 * muessen C3/E3 aus G-Dur und im 2. Durchlauf F3/A3 aus C-Dur gleiten -
 * NICHT aus ihren eigenen Geistern (dist == 0). */
static int pp15a_case(void)
{
    static const int cMaj[3] = { 48, 52, 55 };
    static const int fMaj[3] = { 53, 57, 60 };
    static const int gMaj[3] = { 55, 59, 62 };
    PL_PolyEngine* e = make_engine_det(PL_VOICE_MOTOR_WSOLA,
                                       PL_PORTAMENTO_ALWAYS, 775.0f,
                                       PL_UNISON_2X, 12);
    float c3s, e3s, c3m, e3m, c3e, e3e, f3s, a3s, f3e, a3e;
    int ok1, ok2;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    /* Target Note: A4-Detektion 440 Hz -> Ziel-Faktor == note_factor(note). */
    pl_poly_engine_set_detected_f0(e, 440.0f, 1);

    /* Durchlauf 1: C -> F -> G, je 300 ms halten, 50 ms Pause. */
    pp15_chord_on(e, cMaj, 3); process_ms(e, 300.0f);
    pp15_chord_off(e, cMaj, 3); process_ms(e, 50.0f);
    pp15_chord_on(e, fMaj, 3); process_ms(e, 300.0f);
    pp15_chord_off(e, fMaj, 3); process_ms(e, 50.0f);
    pp15_chord_on(e, gMaj, 3); process_ms(e, 300.0f);
    pp15_chord_off(e, gMaj, 3); process_ms(e, 50.0f);

    /* Rueckkehr zu C: bewegte Toene C3 (aus G3) und E3 (aus G3/B3). */
    pp15_chord_on(e, cMaj, 3);
    c3s = factor_of(e, 48);
    e3s = factor_of(e, 52);
    process_ms(e, 150.0f);
    c3m = factor_of(e, 48);
    e3m = factor_of(e, 52);
    process_ms(e, 2350.0f);
    c3e = factor_of(e, 48);
    e3e = factor_of(e, 52);

    /* Durchlauf 2: C -> F. F3/A3 duerfen NICHT in die alten F-A-C-Geister. */
    pp15_chord_off(e, cMaj, 3); process_ms(e, 50.0f);
    pp15_chord_on(e, fMaj, 3);
    f3s = factor_of(e, 53);
    a3s = factor_of(e, 57);
    process_ms(e, 2500.0f);
    f3e = factor_of(e, 53);
    a3e = factor_of(e, 57);
    pl_poly_engine_destroy(&e);

    ok1 = (c3s > 0.0f && e3s > 0.0f)
       && (pp15_dist_from_target(c3s, 48) >= 0.5)
       && (pp15_dist_from_target(e3s, 52) >= 0.5)
       && (pp15_dist_from_target(c3m, 48)
             < pp15_dist_from_target(c3s, 48) - 0.1)
       && (pp15_dist_from_target(e3m, 52)
             < pp15_dist_from_target(e3s, 52) - 0.1)
       && (pp15_dist_from_target(c3e, 48) < 0.4)
       && (pp15_dist_from_target(e3e, 52) < 0.4);
    ok2 = (f3s > 0.0f && a3s > 0.0f)
       && (pp15_dist_from_target(f3s, 53) >= 0.5)
       && (pp15_dist_from_target(a3s, 57) >= 0.5)
       && (pp15_dist_from_target(f3e, 53) < 0.4)
       && (pp15_dist_from_target(a3e, 57) < 0.4);

    {
        char buf[320];
        snprintf(buf, sizeof(buf),
                 "G->C: C3 %.1f st/E3 %.1f st (Start), F->C %.1f/%.1f st "
                 "(2. Lauf), Ziel erreicht %.2f/%.2f st",
                 pp15_dist_from_target(c3s, 48),
                 pp15_dist_from_target(e3s, 52),
                 pp15_dist_from_target(f3s, 53),
                 pp15_dist_from_target(a3s, 57),
                 pp15_dist_from_target(f3e, 53),
                 pp15_dist_from_target(a3e, 57));
        return report("PP15a", ok1 && ok2, buf);
    }
}

/* PP15b: Ueberlappende Akkord-Schleife F-A-C -> C-E-G -> F-A-C (Always).
 * Beim Halten von C-E-G muss das neue F aus dem gehaltenen E gleiten, nicht
 * aus dem alten F aus recent[]. */
static int pp15b_case(void)
{
    static const int fMaj[3] = { 53, 57, 60 };
    static const int cMaj[3] = { 48, 52, 55 };
    PL_PolyEngine* e = make_engine_uni(PL_PORTAMENTO_ALWAYS, 775.0f,
                                       PL_UNISON_OFF, 8);
    float fs, as;
    int ok;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    pp15_chord_on(e, fMaj, 3); process_ms(e, 300.0f);
    pp15_chord_off(e, fMaj, 3); process_ms(e, 50.0f);

    pp15_chord_on(e, cMaj, 3); process_ms(e, 300.0f);
    /* F-A-C druecken, waehrend C-E-G noch gehalten wird. */
    pp15_chord_on(e, fMaj, 3);
    fs = factor_of(e, 53);
    as = factor_of(e, 57);
    pl_poly_engine_destroy(&e);

    ok = (fs > 0.0f && as > 0.0f)
      && (pp15_dist_from_target(fs, 53) >= 0.5)
      && (pp15_dist_from_target(as, 57) >= 0.5);

    {
        char buf[240];
        snprintf(buf, sizeof(buf),
                 "F aus gehaltenem E: F3 %.1f st, A3 %.1f st vom Ziel "
                 "(nicht 0 = Geist)", pp15_dist_from_target(fs, 53),
                 pp15_dist_from_target(as, 57));
        return report("PP15b", ok, buf);
    }
}

/* PP15c: Einzelnoten-Pendel C4 -> E4 -> C4 (Always, MIDI Poly). Rueckkehr
 * muss aus E4 gleiten, nicht aus dem alten C4-Geist. */
static int pp15c_case(void)
{
    /* Glide 300 ms: E4 erreicht vor dem Loslassen gut die Haelfte seines Weges,
     * sodass die Rueckkehr sichtbar (>= 0.5 st) aus E4 statt aus dem alten C4
     * gleitet. Der Geist-Bug wuerde mit dist==0 auf 0 st snappen. */
    PL_PolyEngine* e = make_engine_uni(PL_PORTAMENTO_ALWAYS, 300.0f,
                                       PL_UNISON_OFF, 8);
    float fstart, fmid, fend;
    int ok;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    pl_poly_engine_note_on(e, 60, 100); process_ms(e, 200.0f);
    pl_poly_engine_note_off(e, 60);     process_ms(e, 60.0f);
    pl_poly_engine_note_on(e, 64, 100); process_ms(e, 200.0f);
    pl_poly_engine_note_off(e, 64);     process_ms(e, 60.0f);

    pl_poly_engine_note_on(e, 60, 100);
    fstart = factor_of(e, 60);
    process_ms(e, 150.0f);
    fmid = factor_of(e, 60);
    process_ms(e, 2350.0f);
    fend = factor_of(e, 60);
    pl_poly_engine_destroy(&e);

    ok = (fstart > 0.0f)
      && (pp15_dist_from_target(fstart, 60) >= 0.5)
      && (pp15_dist_from_target(fmid, 60)
            < pp15_dist_from_target(fstart, 60) - 0.1)
      && (pp15_dist_from_target(fend, 60) < 0.3);

    {
        char buf[220];
        snprintf(buf, sizeof(buf),
                 "C4 rueck aus E4: Start %.1f st, 150 ms %.1f st, Ende %.2f st",
                 pp15_dist_from_target(fstart, 60),
                 pp15_dist_from_target(fmid, 60),
                 pp15_dist_from_target(fend, 60));
        return report("PP15c", ok, buf);
    }
}

static int test_pp15(void)
{
    int failures = 0;
    failures += pp15a_case();
    failures += pp15b_case();
    failures += pp15c_case();
    return failures;
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("WP-92/WP-100b/WP-100c/WP-100d Portamento-Tests (PP1-PP15), "
           "SR=%d Hz\n", PP_SR);

    g_failures += test_pp1();
    g_failures += test_pp2();
    g_failures += test_pp3();
    g_failures += test_pp4();
    g_failures += test_pp5();
    g_failures += test_pp6();
    g_failures += test_pp7();
    g_failures += test_pp8();
    g_failures += test_pp9();
    g_failures += test_pp10();
    g_failures += test_pp11();
    g_failures += test_pp12();
    g_failures += test_pp13();
    g_failures += test_pp14();
    g_failures += test_pp15();

    if (g_failures == 0)
        printf("poly_portamento: ALLE Tests PASS\n");
    else
        printf("poly_portamento: %d Test(s) FAIL\n", g_failures);

    return (g_failures == 0) ? 0 : 1;
}
