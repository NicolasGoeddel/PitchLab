/*
 * PitchLab - Ein-Stimmen-Spielverhalten (WP-49, MIDI_MONO)
 *
 * WAS HIER GEPRUEFT WIRD
 *   MIDI_MONO soll sich wie ein einstimmiges Instrument spielen:
 *
 *   - Ein NEUER Ton uebernimmt die LAUFENDE Stimme (Zielnote + Faktor), statt
 *     eine neue Stimme zu starten. Es gibt weder die 20-ms-Verdraengungsblende
 *     noch ein erneutes 85-ms-Einschwingen; die Schnelligkeit bestimmt allein
 *     die Glide-Glaettung (glideMs).
 *   - Gehaltene Noten liegen auf einem Stapel (Last-Note-Priority): der zuletzt
 *     angeschlagene noch gehaltene Ton klingt; wird er losgelassen, faellt der
 *     Klang auf den darunter noch gehaltenen Ton zurueck - ebenfalls per
 *     Uebernahme, nicht als neue Stimme.
 *   - Der allererste Ton aus der Stille startet weiterhin regulaer mit
 *     Einblendung (Schutz gegen Knackser).
 *
 * MESSAUFBAU
 *   48 kHz, Block 64 (1,33 ms Aufloesung), FFT 4096, 100 % Wet,
 *   pitchReference = FIXED_A4 (Referenznote 69, A4 = 440 Hz). Damit ist der
 *   Zielfaktor jeder Note exakt bekannt, unabhaengig von der Tonhoehenerkennung
 *   (Note 69 -> Faktor 1,0; Note 81 -> Faktor 2,0).
 *
 *   A1  Anschlag: Zeit bis 63 % der Zieltonhoehe (Faktor 1,632 von 1,0 -> 2,0)
 *       bei einem Notenwechsel, fuer glideMs = 0 / 20 / 80.
 *       IST-ZUSTAND VOR WP-49 (gemessen auf baa684e): 34,7 / 56,0 / 120,0 ms.
 *       Nach WP-49: 1,3 / 34,7 / 98,7 ms. Harte Forderung: bei glideMs = 0
 *       deutlich unter 20 ms.
 *       Zusaetzlich (nur Ausgabe, keine Schwelle): wann 440 Hz gegenueber
 *       220 Hz spektral dominiert - das ist die hoerbare Schwelle. Sie ist
 *       durch die Frame-Rate des Phasen-Vocoders (1024 Samples = 21,3 ms)
 *       begrenzt: 50,5 ms statt vorher 93,2 ms bei glideMs = 0.
 *   S1  Stapel: C (60) -> G (67) -> G los (zurueck zu C) -> C los (still).
 *   S2  Note-Off einer NICHT oben liegenden Note aendert den Klang nicht.
 *   S3  Drei Noten gestapelt, von oben nach unten abbauen.
 *   S4  Panik (All-Notes-Off) mitten im Stapel: still und danach spielbar.
 *   L   Pegel einer schnellen Linie (8 Noten in 1 s) im eingeschwungenen
 *       Zustand ueber tests/support/pl_level_probe.h, gegen den Stand vor
 *       WP-49: Rauschen (pegeltreu) 0,0479 -> 0,0694 RMS = +3,2 dB, kleinster
 *       Block-RMS 0,0003 -> 0,0345 (die Einblendungs-Luecken sind weg).
 *   K   Klick-Metrik (max. Sample-Delta / RMS, wie tests/mix_test.c) beim
 *       Uebernehmen: Schwelle < 0,5. Gemessen 0,158.
 *   W   Grenzfall: Uebernahme, waehrend die Stimme noch einschwingt
 *       (erster Ton 40 ms alt) - kein Klick, kein Verstummen.
 *   RT  Keine Allokation/Lock im Audio-Pfad (pl_rt_guard).
 *
 * Reines C11, ohne JUCE/Host.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"
#include "pl_level_probe.h"

#define MT_SR      ( 48000 )
#define MT_BLOCK   ( 64 )
#define MT_N       ( MT_SR * 2 )
#define MT_MAX     ( MT_N + 1024 )
#define MT_PI      ( 3.14159265358979323846 )

/* Glide-Werte der Anschlagsmessung. */
#define MT_GLIDE_FAST ( 0.0 )
#define MT_GLIDE_MID  ( 20.0 )
#define MT_GLIDE_SLOW ( 80.0 )

/* Harte Schwelle des Anschlags: Zeit bis 63 % der Zieltonhoehe. */
#define MT_RISE_MAX_MS ( 20.0 )

/* Klick-Schwelle wie tests/mix_test.c. */
#define MT_CLICK_MAX ( 0.5 )

/* Pegel-Schwellen der schnellen Linie (Rausch-Sonde). Der Stand vor WP-49
 * lag bei 0,0479 RMS und 0,0003 im kleinsten Block; die Schwellen liegen
 * deutlich darueber, aber weit unter dem neuen Stand (0,0694 / 0,0345). */
#define MT_LINE_RMS_MIN   ( 0.060 )
#define MT_LINE_BLOCK_MIN ( 0.020 )

/* Hoerbarer Pegel in den Stapel-/Grenzfall-Szenen (linear, Kanal 0). */
#define MT_AUDIBLE ( 0.010 )
#define MT_SILENT  ( 1.0e-4 )

static float g_in0[MT_MAX], g_in1[MT_MAX];
static float g_out0[MT_MAX], g_out1[MT_MAX];

static int  g_failures = 0;
static long g_guard_viol = 0;

typedef struct { int at; int type; int note; int vel; int value; } Ev;

/* ------------------------------------------------------------------ */
/*                              Helfer                                 */
/* ------------------------------------------------------------------ */

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_failures++;
    return ok ? 0 : 1;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* MIDI_MONO, 100 % Wet, FFT 4096, FIXED_A4 mit Referenznote 69. */
static void base_block(PL_ParamBlock* b, double glideMs)
{
    block_defaults(b);
    b->value[PL_PARAM_PITCH_SOURCE]         = (float)PL_SRC_MIDI_MONO;
    b->value[PL_PARAM_PITCH_REFERENCE]      = (float)PL_REF_FIXED_A4;
    b->value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
    b->value[PL_PARAM_A4]                   = 440.0f;
    b->value[PL_PARAM_FFT_SIZE]             = 2.0f;   /* 4096 */
    b->value[PL_PARAM_OVERSAMPLING]         = 0.0f;   /* 4 */
    b->value[PL_PARAM_DRY_WET]              = 100.0f;
    b->value[PL_PARAM_GLIDE_MS]             = (float)glideMs;
    b->value[PL_PARAM_MAX_VOICES]           = 8.0f;
}

static PL_Instance* make_inst(const PL_ParamBlock* b)
{
    PL_Instance* s = pl_instance_create();
    if (s == NULL)
        return NULL;
    if (pl_instance_prepare(s, MT_SR, MT_BLOCK, 2, 2, b) != 0) {
        pl_instance_destroy(&s);
        return NULL;
    }
    return s;
}

static void fill_sine(float* d, int n, double f, float a)
{
    int i;
    for (i = 0; i < n; i++)
        d[i] = a * (float)sin(2.0 * MT_PI * f * (double)i / (double)MT_SR);
}

/* Deterministisches Rauschen (xorshift32, Seed wie offline_render_test.c):
 * pegeltreue Sonde. Ein reiner Sinus hat durch den Phasen-Vocoder einen stark
 * von Faktor und Phasenlage abhaengigen Pegel und taugt nicht als Pegelmass. */
static void fill_noise(float* d, int n, unsigned seed, float a)
{
    unsigned x = seed ? seed : 1u;
    int i;
    for (i = 0; i < n; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        d[i] = a * ((float)(x >> 8) / 8388608.0f - 1.0f);
    }
}

static void ev_set(Ev* e, int at, int type, int note, int vel)
{
    e->at = at;
    e->type = type;
    e->note = note;
    e->vel = vel;
    e->value = 0;
}

/* Rendert [from,to) blockweise aus den vorbereiteten Eingangspuffern und
 * injiziert die Events an ihren absoluten Sample-Positionen. Am Ende wird
 * (optional) der UI-Zustand gelesen. RT-Guard liegt um begin_block/process. */
static void span(PL_Instance* s, const PL_ParamBlock* b, int from, int to,
                 const Ev* evs, int nev, PL_UiState* ui)
{
    int pos, k;
    for (pos = from; pos < to; pos += MT_BLOCK) {
        const int len = (to - pos < MT_BLOCK) ? (to - pos) : MT_BLOCK;
        PL_MidiInEvent bev[8] = {0};

        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        const float* in[2];
        float* out[2];
        int nbev = 0, no = 0;

        for (k = 0; k < nev; ++k) {
            if (evs[k].at >= pos && evs[k].at < pos + len) {
                memset(&bev[nbev], 0, sizeof(bev[nbev]));
                bev[nbev].sampleOffset = evs[k].at - pos;
                bev[nbev].type     = evs[k].type;
                bev[nbev].note     = evs[k].note;
                bev[nbev].velocity = evs[k].vel;
                bev[nbev].value    = evs[k].value;
                nbev++;
            }
        }
        in[0] = g_in0 + pos; in[1] = g_in1 + pos;
        out[0] = g_out0 + pos; out[1] = g_out1 + pos;
        pl_rt_guard_enter("wp49 mono play");
        pl_instance_begin_block(s, (PL_ParamBlock*)b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            nbev ? bev : NULL, nbev, oev,
                            PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();
    }
    if (ui != NULL)
        pl_instance_get_ui(s, ui);
}

static double rms_of(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    if (to > MT_MAX) to = MT_MAX;
    if (to <= from) return 0.0;
    for (i = from; i < to; i++)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(to - from));
}

/* Klick-Metrik wie tests/mix_test.c: max. Sample-Delta / RMS. */
static double click_ratio(const float* x, int from, int to)
{
    double sum = 0.0, maxD = 0.0;
    int i, cnt = 0;
    for (i = from; i < to; i++) {
        sum += (double)x[i] * (double)x[i];
        cnt++;
        if (i > from) {
            const double d = fabs((double)x[i] - (double)x[i - 1]);
            if (d > maxD) maxD = d;
        }
    }
    if (cnt < 2)
        return 0.0;
    {
        const double rms = sqrt(sum / (double)cnt);
        return (rms > 1e-12) ? maxD / rms : 0.0;
    }
}

/* Goertzel-Energie eines Sinus bei `freq` in einem Fenster der Laenge 2*half
 * um `center`. Nur fuer die hoerbare Zusatzangabe der Anschlagsmessung. */
static double energy_at(const float* x, int center, int half, double freq)
{
    const double w = 2.0 * MT_PI * freq / (double)MT_SR;
    double re = 0.0, im = 0.0;
    int i;
    for (i = center - half; i < center + half; i++) {
        const double v = (i >= 0 && i < MT_MAX) ? (double)x[i] : 0.0;
        re += v * cos(w * (double)i);
        im += v * sin(w * (double)i);
    }
    return re * re + im * im;
}

static int first_dominant(const float* x, int from, int to, int half,
                          double f0, double f1)
{
    int i;
    for (i = from; i < to; i += 16)
        if (energy_at(x, i, half, f1) > energy_at(x, i, half, f0))
            return i;
    return -1;
}

/* ------------------------------------------------------------------ */
/*        A1: Anschlag - Zeit bis 63 % der Zieltonhoehe                 */
/* ------------------------------------------------------------------ */
/*
 * Notenwechsel 69 -> 81 bei 0,768 s (Detection laengst eingeschwungen),
 * Faktor 1,0 -> 2,0. Gemessen wird blockweise am geglaetteten Faktor der
 * einen wirksamen Stimme (ui.effectiveFactor) - dieselbe Groesse, mit der der
 * Stand vor WP-49 (106,7 ms bei glideMs = 80 im Messprogramm mit Block 512)
 * erhoben wurde. Zusaetzlich wird ausgegeben, ab wann 440 Hz gegenueber
 * 220 Hz spektral dominiert (hoerbare Schwelle).
 */
static double measure_rise(double glideMs, double* dominantMsOut)
{
    const int EV = 72 * 512 + 384;
    const double target = 2.0;
    const double want = 1.0 + 0.632 * (target - 1.0);
    PL_ParamBlock b;
    PL_Instance* s;
    Ev ev[2];
    PL_UiState ui;
    int pos, hit = -1;
    double riseMs = 99999.0;

    base_block(&b, glideMs);
    fill_sine(g_in0, MT_N, 220.0, 0.3f);
    fill_sine(g_in1, MT_N, 220.0, 0.3f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));

    s = make_inst(&b);
    if (s == NULL)
        return riseMs;
    ev_set(&ev[0], 0,  PL_MIDIIN_NOTE_ON, 69, 100);
    ev_set(&ev[1], EV, PL_MIDIIN_NOTE_ON, 81, 100);

    for (pos = 0; pos < MT_N; pos += MT_BLOCK) {
        Ev one[2];
        int n = 0, k;
        for (k = 0; k < 2; k++)
            if (ev[k].at >= pos && ev[k].at < pos + MT_BLOCK)
                one[n++] = ev[k];
        span(s, &b, pos, pos + MT_BLOCK, one, n, &ui);
        if (hit < 0 && pos + MT_BLOCK > EV
            && (double)ui.effectiveFactor >= want)
            hit = pos + MT_BLOCK;
    }
    g_guard_viol += pl_rt_guard_violation_count();

    if (hit >= 0)
        riseMs = 1000.0 * (double)(hit - EV) / (double)MT_SR;
    if (dominantMsOut != NULL) {
        const int c = first_dominant(g_out0, EV - 600, EV + 12000, 256,
                                     220.0, 440.0);
        *dominantMsOut = (c >= 0)
            ? 1000.0 * (double)(c - EV) / (double)MT_SR : -1.0;
    }
    pl_instance_destroy(&s);
    return riseMs;
}

static void test_anschlag(void)
{
    double d0 = -1.0, d20 = -1.0, d80 = -1.0;
    const double r0  = measure_rise(MT_GLIDE_FAST, &d0);
    const double r20 = measure_rise(MT_GLIDE_MID,  &d20);
    const double r80 = measure_rise(MT_GLIDE_SLOW, &d80);
    char buf[260];

    snprintf(buf, sizeof(buf),
             "63%% der Zieltonhoehe (Faktor 1,0->2,0): glide 0/20/80 = "
             "%.1f/%.1f/%.1f ms (Forderung: glide 0 < %.0f ms)",
             r0, r20, r80, MT_RISE_MAX_MS);
    report("A1", r0 < MT_RISE_MAX_MS && r20 >= r0 && r80 >= r20, buf);

    snprintf(buf, sizeof(buf),
             "hoerbar (440 Hz dominiert 220 Hz): glide 0/20/80 = "
             "%.1f/%.1f/%.1f ms (Frame-Rate des Vocoders: 21,3 ms)",
             d0, d20, d80);
    report("A2", d0 > 0.0 && d0 <= d80, buf);
}

/* ------------------------------------------------------------------ */
/*                S1: C -> G -> G los -> C los                         */
/* ------------------------------------------------------------------ */
static void test_stack_basic(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    Ev ev;
    int ok = 1;
    double rmsBack, rmsTail;
    char buf[300];

    base_block(&b, MT_GLIDE_FAST);
    fill_sine(g_in0, MT_MAX, 220.0, 0.3f);
    fill_sine(g_in1, MT_MAX, 220.0, 0.3f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));
    s = make_inst(&b);
    if (s == NULL) {
        report("S1", 0, "create() NULL");
        return;
    }
    pl_rt_guard_reset();

    /* C1 (Note 60) angeschlagen. */
    ev_set(&ev, 0, PL_MIDIIN_NOTE_ON, 60, 100);
    span(s, &b, 0, 2400, &ev, 1, &ui);
    ok &= (ui.playedNote == 60 && ui.voiceNote[0] == 60
           && ui.activeVoices == 1);

    /* G1 (Note 67) dazu: klingt, uebernimmt die Stimme. */
    ev_set(&ev, 2400, PL_MIDIIN_NOTE_ON, 67, 100);
    span(s, &b, 2400, 4800, &ev, 1, &ui);
    ok &= (ui.playedNote == 67 && ui.voiceNote[0] == 67
           && ui.activeVoices == 1);

    /* G1 los: Ruecksprung auf das darunter gehaltene C1. */
    ev_set(&ev, 4800, PL_MIDIIN_NOTE_OFF, 67, 0);
    span(s, &b, 4800, 7200, &ev, 1, &ui);
    ok &= (ui.playedNote == 60 && ui.voiceNote[0] == 60
           && ui.activeVoices == 1);
    rmsBack = rms_of(g_out0, 4800 + 1600, 7200);

    /* C1 los: Stapel leer -> Gate zu, Stimme in Ruhe. */
    ev_set(&ev, 7200, PL_MIDIIN_NOTE_OFF, 60, 0);
    span(s, &b, 7200, 12000, &ev, 1, &ui);
    ok &= (ui.playedNote == -1 && ui.activeVoices == 0);
    rmsTail = rms_of(g_out0, 7200 + 2400, 12000);
    g_guard_viol += pl_rt_guard_violation_count();

    snprintf(buf, sizeof(buf),
             "C(60)->G(67)->G los->C(60)->C los: Kette %s, Pegel nach "
             "Ruecksprung %.4f > %.4f, Stille danach %.6f < %.4f, "
             "activeVoices %d, playedNote %d",
             ok ? "stimmt" : "FALSCH", rmsBack, MT_AUDIBLE, rmsTail,
             MT_SILENT, ui.activeVoices, ui.playedNote);
    report("S1", ok && rmsBack > MT_AUDIBLE && rmsTail < MT_SILENT, buf);
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/*   S2: Note-Off einer nicht oben liegenden Note aendert nichts       */
/* ------------------------------------------------------------------ */
static void test_stack_middle_off(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    Ev ev;
    int ok = 1;
    char buf[260];

    base_block(&b, MT_GLIDE_FAST);
    fill_sine(g_in0, MT_MAX, 220.0, 0.3f);
    fill_sine(g_in1, MT_MAX, 220.0, 0.3f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));
    s = make_inst(&b);
    if (s == NULL) {
        report("S2", 0, "create() NULL");
        return;
    }
    pl_rt_guard_reset();

    ev_set(&ev, 0, PL_MIDIIN_NOTE_ON, 60, 100);
    span(s, &b, 0, 2400, &ev, 1, &ui);
    ev_set(&ev, 2400, PL_MIDIIN_NOTE_ON, 64, 100);
    span(s, &b, 2400, 4800, &ev, 1, &ui);
    ev_set(&ev, 4800, PL_MIDIIN_NOTE_ON, 67, 100);
    span(s, &b, 4800, 7200, &ev, 1, &ui);
    ok &= (ui.playedNote == 67 && ui.voiceNote[0] == 67);

    /* Mittlere Note (64) loslassen - oben liegt 67, der Klang bleibt. */
    ev_set(&ev, 7200, PL_MIDIIN_NOTE_OFF, 64, 0);
    span(s, &b, 7200, 9600, &ev, 1, &ui);
    ok &= (ui.playedNote == 67 && ui.voiceNote[0] == 67
           && ui.activeVoices == 1);
    g_guard_viol += pl_rt_guard_violation_count();

    snprintf(buf, sizeof(buf),
             "60/64/67 gestapelt, 64 losgelassen: playedNote %d (soll 67), "
             "Stimmennote %d (soll 67), activeVoices %d",
             ui.playedNote, ui.voiceNote[0], ui.activeVoices);
    report("S2", ok, buf);
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/*      S3: drei Noten gestapelt, von oben nach unten abbauen          */
/* ------------------------------------------------------------------ */
static void test_stack_three(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    Ev ev;
    int ok = 1, top67, top64, top60, empty;
    char buf[300];

    base_block(&b, MT_GLIDE_FAST);
    fill_sine(g_in0, MT_MAX, 220.0, 0.3f);
    fill_sine(g_in1, MT_MAX, 220.0, 0.3f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));
    s = make_inst(&b);
    if (s == NULL) {
        report("S3", 0, "create() NULL");
        return;
    }
    pl_rt_guard_reset();

    ev_set(&ev, 0, PL_MIDIIN_NOTE_ON, 60, 100);
    span(s, &b, 0, 2400, &ev, 1, &ui);
    ev_set(&ev, 2400, PL_MIDIIN_NOTE_ON, 64, 100);
    span(s, &b, 2400, 4800, &ev, 1, &ui);
    ev_set(&ev, 4800, PL_MIDIIN_NOTE_ON, 67, 100);
    span(s, &b, 4800, 7200, &ev, 1, &ui);
    ok &= (ui.playedNote == 67);

    ev_set(&ev, 7200, PL_MIDIIN_NOTE_OFF, 67, 0);
    span(s, &b, 7200, 9600, &ev, 1, &ui);
    top67 = (ui.playedNote == 64 && ui.voiceNote[0] == 64);

    ev_set(&ev, 9600, PL_MIDIIN_NOTE_OFF, 64, 0);
    span(s, &b, 9600, 12000, &ev, 1, &ui);
    top64 = (ui.playedNote == 60 && ui.voiceNote[0] == 60);

    ev_set(&ev, 12000, PL_MIDIIN_NOTE_OFF, 60, 0);
    span(s, &b, 12000, 15000, &ev, 1, &ui);
    top60 = (ui.playedNote == -1 && ui.activeVoices == 0);
    empty = (rms_of(g_out0, 14000, 15000) < MT_SILENT);
    g_guard_viol += pl_rt_guard_violation_count();

    ok &= top67 && top64 && top60 && empty;
    snprintf(buf, sizeof(buf),
             "60/64/67 von oben abbauen: nach Off(67) -> 64 %s, nach Off(64) "
             "-> 60 %s, nach Off(60) -> still %s (Pegel %.6f)",
             top67 ? "ok" : "FALSCH", top64 ? "ok" : "FALSCH",
             (top60 && empty) ? "ok" : "FALSCH",
             rms_of(g_out0, 14000, 15000));
    report("S3", ok, buf);
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/*           S4: Panik mitten im Stapel, danach spielbar               */
/* ------------------------------------------------------------------ */
static void test_stack_panic(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    Ev ev;
    int ok = 1;
    int afterPanicTop, afterPanicSilent, playable;
    double rmsPlay;
    char buf[300];

    base_block(&b, MT_GLIDE_FAST);
    fill_sine(g_in0, MT_MAX, 220.0, 0.3f);
    fill_sine(g_in1, MT_MAX, 220.0, 0.3f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));
    s = make_inst(&b);
    if (s == NULL) {
        report("S4", 0, "create() NULL");
        return;
    }
    pl_rt_guard_reset();

    ev_set(&ev, 0, PL_MIDIIN_NOTE_ON, 60, 100);
    span(s, &b, 0, 2400, &ev, 1, &ui);
    ev_set(&ev, 2400, PL_MIDIIN_NOTE_ON, 64, 100);
    span(s, &b, 2400, 4800, &ev, 1, &ui);
    ev_set(&ev, 4800, PL_MIDIIN_NOTE_ON, 67, 100);
    span(s, &b, 4800, 7200, &ev, 1, &ui);

    /* Panik/All-Notes-Off mitten im Stapel. */
    ev_set(&ev, 7200, PL_MIDIIN_ALL_NOTES_OFF, 0, 0);
    span(s, &b, 7200, 12000, &ev, 1, &ui);
    afterPanicTop = (ui.playedNote == -1);
    afterPanicSilent = (ui.activeVoices == 0
                        && rms_of(g_out0, 10000, 12000) < MT_SILENT);

    /* Danach wieder spielbar: neuer Ton klingt sauber. */
    ev_set(&ev, 12000, PL_MIDIIN_NOTE_ON, 72, 100);
    span(s, &b, 12000, 16800, &ev, 1, &ui);
    rmsPlay = rms_of(g_out0, 13600, 16800);
    playable = (ui.playedNote == 72 && ui.voiceNote[0] == 72
                && ui.activeVoices == 1 && rmsPlay > MT_AUDIBLE);
    g_guard_viol += pl_rt_guard_violation_count();

    ok = afterPanicTop && afterPanicSilent && playable;
    snprintf(buf, sizeof(buf),
             "Panik im Stapel: playedNote -1 %s, still %s, danach Note 72 "
             "klingt %s (Pegel %.4f)",
             afterPanicTop ? "ok" : "FALSCH",
             afterPanicSilent ? "ok" : "FALSCH",
             playable ? "ok" : "FALSCH", rmsPlay);
    report("S4", ok, buf);
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/*        L/K: Pegel und Klick einer schnellen Linie                   */
/* ------------------------------------------------------------------ */
/* 8 Noten in 1 s (je 125 ms, 64 Samples Luecke vor dem naechsten On). */
static void fast_line_events(Ev* ev, int* nev, int step)
{
    static const int notes[8] = { 69, 71, 72, 74, 76, 77, 79, 81 };
    int k, n = 0;
    for (k = 0; k < 8; k++) {
        ev_set(&ev[n], k * step, PL_MIDIIN_NOTE_ON, notes[k], 100);
        n++;
        ev_set(&ev[n], k * step + step - 64, PL_MIDIIN_NOTE_OFF, notes[k], 0);
        n++;
    }
    *nev = n;
}

static void test_level_and_click(void)
{
    const int step = MT_SR / 8;
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    Ev ev[16];
    int nev = 0, pos;
    PL_LevelWindowSpec w;
    PL_LevelResult lv;
    const float* chans[2];
    double minBlockRms = 1e9, clickNoise, clickSine;
    char buf[320];

    /* K: Klick-Metrik auf einem Sinus (Rauschen hat naturgemaess grosse
     * Sample-Spruenge und taugt dafuer nicht). */
    base_block(&b, MT_GLIDE_FAST);
    fill_sine(g_in0, MT_MAX, 220.0, 0.3f);
    fill_sine(g_in1, MT_MAX, 220.0, 0.3f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));
    s = make_inst(&b);
    if (s == NULL) {
        report("K", 0, "create() NULL");
        return;
    }
    fast_line_events(ev, &nev, step);
    pl_rt_guard_reset();
    span(s, &b, 0, 2 * MT_SR, ev, nev, &ui);
    clickSine = click_ratio(g_out0, 0, 2 * MT_SR);
    g_guard_viol += pl_rt_guard_violation_count();
    pl_instance_destroy(&s);

    /* L: Pegel mit Rauschen (pegeltreu) im eingeschwungenen Zustand. */
    fill_noise(g_in0, MT_MAX, 0x1BADB002u, 0.3f);
    fill_noise(g_in1, MT_MAX, 0x1BADB002u, 0.3f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));
    s = make_inst(&b);
    if (s == NULL) {
        report("L", 0, "create() NULL");
        return;
    }
    pl_rt_guard_reset();
    span(s, &b, 0, 2 * MT_SR, ev, nev, &ui);
    g_guard_viol += pl_rt_guard_violation_count();
    clickNoise = click_ratio(g_out0, 0, 2 * MT_SR);

    memset(&w, 0, sizeof(w));
    w.sampleRate     = MT_SR;
    w.latencySamples = pl_instance_latency(s);
    w.warmupMs       = 85.0f;          /* Poly-Einblendung des ersten Tons */
    w.glideMs        = (float)MT_GLIDE_FAST;
    w.guardMs        = 20.0f;
    w.windowMs       = 300;
    w.onsetSample    = 0;
    chans[0] = g_out0; chans[1] = g_out1;
    pl_level_measure_channels(chans, 2, 2 * MT_SR, &w, &lv);

    for (pos = 200 * MT_SR / 1000; pos + MT_BLOCK <= MT_SR; pos += MT_BLOCK) {
        const double r = rms_of(g_out0, pos, pos + MT_BLOCK);
        if (r < minBlockRms) minBlockRms = r;
    }
    pl_instance_destroy(&s);

    snprintf(buf, sizeof(buf),
             "8 Noten in 1 s: RMS im eingeschwungenen Zustand %.4f "
             "(%.1f dBFS, vorher 0,0479), kleinster Block-RMS %.4f "
             "(vorher 0,0003); Klick %.3f (Sinus) / %.2f (Rauschen, ohne "
             "Aussage)",
             lv.rms, 20.0 * log10(lv.rms + 1e-12), minBlockRms, clickSine,
             clickNoise);
    report("L", lv.rms > MT_LINE_RMS_MIN && minBlockRms > MT_LINE_BLOCK_MIN,
           buf);
    snprintf(buf, sizeof(buf), "Klick beim Uebernehmen %.3f < %.1f", clickSine,
             MT_CLICK_MAX);
    report("K", clickSine < MT_CLICK_MAX, buf);
}

/* ------------------------------------------------------------------ */
/*      W: Uebernahme, waehrend die Stimme noch einschwingt            */
/* ------------------------------------------------------------------ */
static void test_warm_takeover(void)
{
    const int EV = 40 * MT_SR / 1000;   /* 1920 Samples = 40 ms */
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    Ev ev[2];
    double click, rmsLate, factor;
    int ok;

    base_block(&b, MT_GLIDE_SLOW);      /* 80 ms: der Faktor gleitet noch */
    fill_sine(g_in0, MT_MAX, 220.0, 0.3f);
    fill_sine(g_in1, MT_MAX, 220.0, 0.3f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));
    s = make_inst(&b);
    if (s == NULL) {
        report("W", 0, "create() NULL");
        return;
    }
    pl_rt_guard_reset();
    ev_set(&ev[0], 0,  PL_MIDIIN_NOTE_ON, 69, 100);
    ev_set(&ev[1], EV, PL_MIDIIN_NOTE_ON, 81, 100);
    span(s, &b, 0, MT_SR, ev, 2, &ui);
    g_guard_viol += pl_rt_guard_violation_count();

    click   = click_ratio(g_out0, 0, MT_SR);
    rmsLate = rms_of(g_out0, MT_SR / 2, MT_SR);
    factor  = (double)ui.effectiveFactor;

    ok = (click < MT_CLICK_MAX) && (rmsLate > MT_AUDIBLE)
         && (factor > 1.5) && isfinite(g_out0[MT_SR - 1]);
    {
        char buf[260];
        snprintf(buf, sizeof(buf),
                 "erster Ton 40 ms alt, dann Uebernahme: Klick %.3f < %.1f, "
                 "RMS ab 0,5 s %.4f > %.4f, Endfaktor %.3f (Ziel 2,0)",
                 click, MT_CLICK_MAX, rmsLate, MT_AUDIBLE, factor);
        report("W", ok, buf);
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/*                              main                                   */
/* ------------------------------------------------------------------ */
int main(void)
{
    printf("PitchLab WP-49 - Ein-Stimmen-Spielverhalten (MIDI_MONO)\n");
    printf("SR %d, Block %d, FFT 4096, Latenz %d Samples, 100 %% Wet, "
           "FIXED_A4 (Ref-Note 69)\n\n",
           MT_SR, MT_BLOCK, pl_latency_samples(4096));
    printf("--- A: Anschlag beim Notenwechsel ---\n");
    test_anschlag();
    printf("\n--- S: Notenstapel (Last-Note-Priority) ---\n");
    test_stack_basic();
    test_stack_middle_off();
    test_stack_three();
    test_stack_panic();
    printf("\n--- L/K: schnelle Linie (Pegel, Klick) ---\n");
    test_level_and_click();
    printf("\n--- W: Uebernahme waehrend des Einschwingens ---\n");
    test_warm_takeover();

    printf("\n");
    {
        char buf[120];
        snprintf(buf, sizeof(buf), "Verstoesse insgesamt: %ld (Mechanismus: %s)",
                 g_guard_viol, pl_rt_guard_mechanism_name());
        report("RT", g_guard_viol == 0, buf);
    }

    printf("\n%s (%d Fehler)\n",
           g_failures == 0 ? "ERGEBNIS: alle Pruefungen gruen"
                           : "ERGEBNIS: FEHLER",
           g_failures);
    return (g_failures == 0) ? 0 : 1;
}
