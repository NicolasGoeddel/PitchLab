/*
 * PitchLab - WP-87b: MPE & native CLAP Note Expression input tests (MI1..MI15).
 *
 * Pure C11, deterministic, synthetic, RT-Guard verified.
 */

#include "pl_instance.h"
#include "pl_midi_types.h"
#include "pl_params.h"
#include "pl_rt_guard.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MI_SR (48000)
#define MI_PI (3.14159265358979323846)
#define MI_MAX_BLOCKS (300)

static int g_failures = 0;

static void check(int cond, const char* id, const char* msg)
{
    printf("  [%s] %-34s %s\n", cond ? "PASS" : "FAIL", id, msg ? msg : "");
    if (!cond) ++g_failures;
}

static void init_params(PL_ParamBlock* pb)
{
    int i;
    memset(pb, 0, sizeof(*pb));
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        const PL_ParamId id = pl_params_id_at(i);
        if (d != NULL && (int)id >= 0 && (int)id < PL_PARAM_COUNT)
            pb->value[(int)id] = (float)d->def;
    }
    pb->generation = 0;
}

static void setup_poly(PL_ParamBlock* pb, int motor, int maxVoices, int mpeInMode)
{
    init_params(pb);
    pb->value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    pb->value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
    pb->value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
    pb->value[PL_PARAM_A4] = 440.0f;
    pb->value[PL_PARAM_ENGINE_MOTOR] = (float)motor;
    pb->value[PL_PARAM_MAX_VOICES] = (float)maxVoices;
    pb->value[PL_PARAM_DRY_WET] = 100.0f;
    pb->value[PL_PARAM_MPE_IN_MODE] = (float)mpeInMode;
}

static PL_Instance* make_instance(PL_ParamBlock* pb, int block)
{
    PL_Instance* inst = pl_instance_create();
    if (inst == NULL) return NULL;
    if (pl_instance_prepare(inst, (double)MI_SR, block, 1, 1, pb) != 0) {
        pl_instance_destroy(&inst);
        return NULL;
    }
    pl_instance_service(inst);
    pl_instance_service(inst);
    return inst;
}

static void fill_sine(float* buf, int n, double hz, float amp, double* phase)
{
    const double inc = 2.0 * MI_PI * hz / (double)MI_SR;
    int i;
    for (i = 0; i < n; ++i)
        buf[i] = amp * (float)sin(*phase + inc * (double)i);
    *phase = fmod(*phase + inc * (double)n, 2.0 * MI_PI);
}

static void fill_vocal(float* buf, int n, double hz, double* phase)
{
    const double inc = 2.0 * MI_PI * hz / (double)MI_SR;
    int i;
    for (i = 0; i < n; ++i) {
        const double x = *phase + inc * (double)i;
        const double v = sin(x) + 0.50 * sin(2.0 * x) + 0.30 * sin(3.0 * x) + 0.20 * sin(4.0 * x);
        buf[i] = 0.12f * (float)v;
    }
    *phase = fmod(*phase + inc * (double)n, 2.0 * MI_PI);
}

static void run_block(PL_Instance* inst, PL_ParamBlock* pb, float* in, float* out, int block,
                      const PL_MidiInEvent* evs, int nev, PL_MidiOutEvent* oevs, int maxO, int* nO)
{
    const float* ip[1] = {in};
    float* op[1] = {out};
    pb->generation++;
    pl_instance_begin_block(inst, pb);
    pl_instance_process(inst, (const float* const*)ip, op, 1, 1, block, evs, nev, oevs, maxO, nO);
}

static PL_MidiInEvent mk_ev(int off, int type, int ch, int note, int vel, int val, int32_t noteId,
                            float expr)
{
    PL_MidiInEvent e;
    memset(&e, 0, sizeof(e));
    e.sampleOffset = off;
    e.type = type;
    e.channel = ch;
    e.note = note;
    e.velocity = vel;
    e.value = val;
    e.noteId = noteId;
    e.exprValue = expr;
    return e;
}

static uint64_t hash_floats(uint64_t h, const float* a, int n)
{
    const unsigned char* p = (const unsigned char*)a;
    int i;
    for (i = 0; i < (int)(n * (int)sizeof(float)); ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static int all_finite(const float* a, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(a[i])) return 0;
    return 1;
}

static double expected_factor(int note, double semis)
{
    return pow(2.0, ((double)note - 69.0 + semis) / 12.0);
}

static double cents_err(float got, double expected)
{
    if (!(got > 0.0f) || !isfinite(got) || !(expected > 0.0)) return 1.0e9;
    return 1200.0 * log2((double)got / expected);
}

static float find_voice_factor_for_note(const PL_UiState* ui, int note)
{
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if ((ui->voiceState[v] == PL_VOICE_ACTIVE || ui->voiceState[v] == PL_VOICE_PRIMING ||
             ui->voiceState[v] == PL_VOICE_RELEASING) &&
            ui->voiceNote[v] == note)
            return ui->voiceFactor[v];
    }
    return 0.0f;
}

/* ------------------------------------------------------------------------- */
/* MI1 Legacy MIDI bit-identity                                             */
/* ------------------------------------------------------------------------- */
static void test_mi1(void)
{
    PL_ParamBlock pb;
    PL_Instance *a, *b;
    float in[256], out[256];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int nO = 0, bi, v;
    double phaseA = 0.0, phaseB = 0.0;
    uint64_t hA = 1469598103934665603ull;
    uint64_t hB = 1469598103934665603ull;
    int finite = 1;
    PL_UiState ui;

    printf("\n[MI1] Legacy MIDI bit-identity\n");
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    a = make_instance(&pb, 256);
    b = make_instance(&pb, 256);
    check(a != NULL && b != NULL, "MI1.setup", "instances created");
    if (a == NULL || b == NULL) {
        if (a) pl_instance_destroy(&a);
        if (b) pl_instance_destroy(&b);
        return;
    }

    for (bi = 0; bi < 32; ++bi) {
        PL_MidiInEvent evs[4];
        int nev = 0;
        fill_sine(in, 256, 220.0, 0.30f, &phaseA);
        if (bi == 0) {
            evs[nev++] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 0, 0.0f);
        } else if (bi == 4) {
            evs[nev++] = mk_ev(64, PL_MIDIIN_PITCH_BEND, 1, 0, 0, 12000, 0, 0.0f);
        } else if (bi == 8) {
            evs[nev++] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 64, 90, 0, 0, 0.0f);
        } else if (bi == 14) {
            evs[nev++] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 60, 0, 0, 0, 0.0f);
        } else if (bi == 16) {
            evs[nev++] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 64, 0, 0, 0, 0.0f);
        } else if (bi == 24) {
            evs[nev++] = mk_ev(0, PL_MIDIIN_PITCH_BEND, 1, 0, 0, 8192, 0, 0.0f);
        }
        run_block(a, &pb, in, out, 256, evs, nev, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        if (!all_finite(out, 256)) finite = 0;
        hA = hash_floats(hA, out, 256);

        fill_sine(in, 256, 220.0, 0.30f, &phaseB);
        run_block(b, &pb, in, out, 256, evs, nev, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        if (!all_finite(out, 256)) finite = 0;
        hB = hash_floats(hB, out, 256);
    }
    pl_instance_get_ui(a, &ui);
    check(finite && hA == hB, "MI1a", "legacy MIDI poly + pitch bend deterministic/bit-identical");
    check(ui.voiceLimitOverflow == 0 && ui.mpeInZoneActive == 0, "MI1b",
          "voiceLimitOverflow == 0, mpeInZoneActive == 0");
    (void)v;
    pl_instance_destroy(&a);
    pl_instance_destroy(&b);
}

/* ------------------------------------------------------------------------- */
/* MI2 Duplicate-pitch multi-voice independence                             */
/* ------------------------------------------------------------------------- */
static void test_mi2(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[256], out[256];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_MidiInEvent evs[6];
    int nO = 0, bi, v, found4 = 0, found7 = 0, activeOk = 0;
    double phase = 0.0;
    PL_UiState ui;

    printf("\n[MI2] Duplicate-pitch multi-voice independence\n");
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    inst = make_instance(&pb, 256);
    check(inst != NULL, "MI2.setup", "instance created");
    if (inst == NULL) return;

    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 1, 0.0f);
    evs[1] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 2, 0.0f);
    evs[2] = mk_ev(0, PL_MIDIIN_NOTE_TUNING, 1, 60, 0, 0, 1, 4.0f);
    evs[3] = mk_ev(0, PL_MIDIIN_NOTE_TUNING, 1, 60, 0, 0, 2, 7.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 4, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (ui.voiceState[v] == PL_VOICE_ACTIVE) activeOk++;
        if (ui.voiceState[v] == PL_VOICE_ACTIVE) {
            if (fabs(cents_err(ui.voiceFactor[v], expected_factor(60, 4.0))) <= 5.0) found4 = 1;
            if (fabs(cents_err(ui.voiceFactor[v], expected_factor(60, 7.0))) <= 5.0) found7 = 1;
        }
    }
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "active=%d tuned4=%d tuned7=%d", ui.activeVoices, found4,
                 found7);
        check(ui.activeVoices == 2 && activeOk == 2 && found4 && found7,
              "MI2a duplicate C4 voices independent (+4/+7 st)", detail);
    }

    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 60, 0, 0, 1, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 20; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    found7 = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (ui.voiceState[v] == PL_VOICE_ACTIVE &&
            fabs(cents_err(ui.voiceFactor[v], expected_factor(60, 7.0))) <= 5.0)
            found7 = 1;
    }
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "active=%d found7=%d held=%d f7=%.5f", ui.activeVoices,
                 found7, ui.midiInHeldVoices, find_voice_factor_for_note(&ui, 60));
        check(ui.activeVoices == 1 && found7 && ui.midiInHeldVoices == 1,
              "MI2b releasing voice 1 leaves voice 2 (+7 st) undisturbed", detail);
    }
    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/* MI3 Wide per-voice pitch bend & initial snap                             */
/* ------------------------------------------------------------------------- */
static void test_mi3(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[256], out[256];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_MidiInEvent evs[4];
    int nO = 0, bi, v;
    double phase = 0.0;
    PL_UiState ui;
    double semi;

    printf("\n[MI3] Wide per-voice pitch bend & initial note-on snap\n");

    /* MI3a: CLAP NOTE_ON + NOTE_TUNING(+19 st) at the same sample offset. */
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    pb.value[PL_PARAM_GLIDE_MS] = 200.0f;
    inst = make_instance(&pb, 256);
    if (inst == NULL) {
        check(0, "MI3a.setup", "instance");
        return;
    }
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 5, 0.0f);
    evs[1] = mk_ev(0, PL_MIDIIN_NOTE_TUNING, 1, 60, 0, 0, 5, 19.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 2, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    pl_instance_get_ui(inst, &ui);
    semi = -999.0;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (ui.voiceState[v] == PL_VOICE_ACTIVE || ui.voiceState[v] == PL_VOICE_PRIMING) {
            semi = cents_err(ui.voiceFactor[v], expected_factor(60, 19.0));
            break;
        }
    }
    check(fabs(semi) <= 10.0, "MI3a immediate +19 st lock from block 0",
          "no 0 -> +19 st glide ramp");
    pl_instance_destroy(&inst);

    /* MI3b: MPE PITCH_BEND before NOTE_ON on Ch 2 in forced 48 st mode. */
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_48ST);
    inst = make_instance(&pb, 256);
    if (inst == NULL) {
        check(0, "MI3b.setup", "instance");
        return;
    }
    {
        const int bend = 11435; /* ~ +19.0 st at +/-48 st */
        evs[0] = mk_ev(0, PL_MIDIIN_PITCH_BEND, 2, 0, 0, bend, 0, 0.0f);
        evs[1] = mk_ev(0, PL_MIDIIN_NOTE_ON, 2, 60, 100, 0, 0, 0.0f);
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, evs, 2, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        pl_instance_get_ui(inst, &ui);
        {
            const double expSemi = ((double)bend - 8192.0) / 8192.0 * 48.0;
            semi = cents_err(find_voice_factor_for_note(&ui, 60), expected_factor(60, expSemi));
            check(fabs(semi) <= 10.0 && ui.mpeInZoneActive == 1,
                  "MI3b MPE pending bend snapped on Note-On", "forced MPE 48 st, Ch 2");
        }
    }
    pl_instance_destroy(&inst);

    /* MI3c: smooth step tracking every 5 ms with Glide = 200 ms. */
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    pb.value[PL_PARAM_GLIDE_MS] = 200.0f;
    inst = make_instance(&pb, 240);
    if (inst == NULL) {
        check(0, "MI3c.setup", "instance");
        return;
    }
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 9, 0.0f);
    fill_sine(in, 240, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 240, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 20; ++bi) {
        fill_sine(in, 240, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 240, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_TUNING, 1, 60, 0, 0, 9, 12.0f);
    fill_sine(in, 240, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 240, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 240, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 240, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    semi = 12.0 * log2((double)find_voice_factor_for_note(&ui, 60) / expected_factor(60, 0.0));
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "semi=%.3f factor=%.5f state0=%d note0=%d", semi,
                 ui.voiceFactor[0], ui.voiceState[0], ui.voiceNote[0]);
        check(fabs(semi - 12.0) < 0.5, "MI3c +12 st tracked within 50 ms (Glide 200 ms)", detail);
    }
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_TUNING, 1, 60, 0, 0, 9, -12.0f);
    fill_sine(in, 240, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 240, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 240, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 240, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    semi = 12.0 * log2((double)find_voice_factor_for_note(&ui, 60) / expected_factor(60, 0.0));
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "semi=%.3f factor=%.5f state0=%d note0=%d", semi,
                 ui.voiceFactor[0], ui.voiceState[0], ui.voiceNote[0]);
        check(fabs(semi + 12.0) < 0.5, "MI3c -12 st tracked within 50 ms (Glide 200 ms)", detail);
    }
    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/* MI4 Master vs member separation (MPE MCM RPN 6 + RPN 0)                  */
/* ------------------------------------------------------------------------- */
static void test_mi4(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[256], out[256];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_MidiInEvent evs[12];
    int nO = 0, bi, nev = 0;
    double phase = 0.0;
    PL_UiState ui;
    float f60_0, f64_0, f60_1, f64_1, f60_2, f64_2;

    printf("\n[MI4] Master vs member separation (MCM RPN 6 + RPN 0)\n");
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    pb.value[PL_PARAM_PITCH_WHEEL_RANGE] = 2.0f;
    inst = make_instance(&pb, 256);
    if (inst == NULL) {
        check(0, "MI4.setup", "instance");
        return;
    }
    /* MCM Lower Zone 15 members on Ch 1. */
    evs[nev++] = mk_ev(0, PL_MIDIIN_CC, 1, 101, 0, 0, 0, 0.0f);
    evs[nev++] = mk_ev(1, PL_MIDIIN_CC, 1, 100, 0, 6, 0, 0.0f);
    evs[nev++] = mk_ev(2, PL_MIDIIN_CC, 1, 6, 0, 15, 0, 0.0f);
    /* RPN 0 = 24 st on member channel 2. */
    evs[nev++] = mk_ev(3, PL_MIDIIN_CC, 2, 101, 0, 0, 0, 0.0f);
    evs[nev++] = mk_ev(4, PL_MIDIIN_CC, 2, 100, 0, 0, 0, 0.0f);
    evs[nev++] = mk_ev(5, PL_MIDIIN_CC, 2, 6, 0, 24, 0, 0.0f);
    evs[nev++] = mk_ev(6, PL_MIDIIN_NOTE_ON, 2, 60, 100, 0, 0, 0.0f);
    evs[nev++] = mk_ev(7, PL_MIDIIN_NOTE_ON, 1, 64, 100, 0, 0, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, nev, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    f60_0 = find_voice_factor_for_note(&ui, 60);
    f64_0 = find_voice_factor_for_note(&ui, 64);
    check(ui.mpeInZoneActive == 1 && ui.activeVoices == 2 &&
              fabs(cents_err(f60_0, expected_factor(60, 0.0))) <= 10.0 &&
              fabs(cents_err(f64_0, expected_factor(64, 0.0))) <= 10.0,
          "MI4a MCM handshake + RPN 0, zone active", NULL);

    /* Member bend Ch 2 = +24 st -> only voice 60 moves. */
    evs[0] = mk_ev(0, PL_MIDIIN_PITCH_BEND, 2, 0, 0, 16383, 0, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 5; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    f60_1 = find_voice_factor_for_note(&ui, 60);
    f64_1 = find_voice_factor_for_note(&ui, 64);
    {
        const double memberSemis = ((double)16383 - 8192.0) / 8192.0 * 24.0;
        check(fabs(cents_err(f60_1, expected_factor(60, memberSemis))) <= 25.0 &&
                  fabs(cents_err(f64_1, expected_factor(64, 0.0))) <= 10.0,
              "MI4b Ch 2 bend bends only Ch 2 voice (+24 st)", NULL);
    }

    /* Master bend Ch 1 = +2 st -> all voices shift by pitchWheelRange. */
    evs[0] = mk_ev(0, PL_MIDIIN_PITCH_BEND, 1, 0, 0, 16383, 0, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 5; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    f60_2 = find_voice_factor_for_note(&ui, 60);
    f64_2 = find_voice_factor_for_note(&ui, 64);
    {
        const double masterSemis = ((double)16383 - 8192.0) / 8192.0 * 2.0;
        check(fabs(cents_err(f64_2, expected_factor(64, masterSemis))) <= 15.0 &&
                  fabs(cents_err(f60_2, expected_factor(60, 23.9970703125 + masterSemis))) <= 30.0,
              "MI4c Ch 1 master bend shifts all voices by +2 st", NULL);
    }
    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/* MI5 Zero double dynamics default + opt-in per-voice pressure             */
/* ------------------------------------------------------------------------- */
static uint64_t mi5_run(const PL_ParamBlock* base, int aftertouchMode, int twoVoices,
                        int withPressure, float p1, float p2, double* tailRmsOut)
{
    PL_ParamBlock pb = *base;
    PL_Instance* inst;
    float in[256], out[256];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_MidiInEvent evs[8];
    int nO = 0, bi, nev = 0;
    double phase = 0.0;
    uint64_t h = 1469598103934665603ull;
    double sumSq = 0.0;
    int tailSamples = 0;

    pb.value[PL_PARAM_AFTERTOUCH_MODE] = (float)aftertouchMode;
    pb.value[PL_PARAM_VELOCITY_DEPTH] = 0.0f;
    inst = make_instance(&pb, 256);
    if (inst == NULL) return 0ull;

    evs[nev++] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 1, 0.0f);
    if (twoVoices) evs[nev++] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 2, 0.0f);
    if (withPressure) {
        evs[nev++] = mk_ev(0, PL_MIDIIN_NOTE_PRESSURE, 1, 60, 0, 0, 1, p1);
        if (twoVoices) evs[nev++] = mk_ev(0, PL_MIDIIN_NOTE_PRESSURE, 1, 60, 0, 0, 2, p2);
    }
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, nev, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    h = hash_floats(h, out, 256);
    for (bi = 0; bi < 24; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        h = hash_floats(h, out, 256);
        if (bi >= 16) {
            int i;
            for (i = 0; i < 256; ++i)
                sumSq += (double)out[i] * (double)out[i];
            tailSamples += 256;
        }
    }
    if (tailRmsOut != NULL)
        *tailRmsOut = (tailSamples > 0) ? sqrt(sumSq / (double)tailSamples) : 0.0;
    pl_instance_destroy(&inst);
    return h;
}

static void test_mi5(void)
{
    PL_ParamBlock pb;
    uint64_t hNo, hWith;
    double rmsLow = 0.0, rmsHigh = 0.0;

    printf("\n[MI5] Zero double-dynamics default + opt-in per-voice pressure\n");
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    hNo = mi5_run(&pb, PL_AFTERTOUCH_OFF, 1, 0, 0.1f, 1.0f, NULL);
    hWith = mi5_run(&pb, PL_AFTERTOUCH_OFF, 1, 1, 0.1f, 1.0f, NULL);
    check(hNo != 0ull && hNo == hWith, "MI5a pressure bit-identical with Aftertouch Off", NULL);

    mi5_run(&pb, PL_AFTERTOUCH_VOLUME, 0, 1, 0.1f, 1.0f, &rmsLow);
    mi5_run(&pb, PL_AFTERTOUCH_VOLUME, 0, 1, 1.0f, 1.0f, &rmsHigh);
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "rms(0.1)=%.5f rms(1.0)=%.5f", rmsLow, rmsHigh);
        check(rmsHigh > rmsLow * 1.05, "MI5b Aftertouch=Gain: voice 2 louder than voice 1", detail);
    }
}

/* ------------------------------------------------------------------------- */
/* MI6 Sustain pedal & NOTE_CHOKE with multi-voice identity                 */
/* ------------------------------------------------------------------------- */
static void test_mi6(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[256], out[256];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_MidiInEvent evs[6];
    int nO = 0, bi;
    double phase = 0.0;
    PL_UiState ui;
    int actAfterSustainOff, heldAfterSustainOff;

    printf("\n[MI6] Sustain pedal & NOTE_CHOKE with multi-voice identity\n");
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    inst = make_instance(&pb, 256);
    if (inst == NULL) {
        check(0, "MI6.setup", "instance");
        return;
    }
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 1, 0.0f);
    evs[1] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 2, 0.0f);
    evs[2] = mk_ev(10, PL_MIDIIN_SUSTAIN, 1, 0, 0, 127, 0, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 3, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 60, 0, 0, 1, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 5; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    check(ui.activeVoices == 2, "MI6a sustained note 1 stays held", NULL);

    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_CHOKE, 1, 60, 0, 0, 2, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    check(ui.activeVoices == 1, "MI6b NOTE_CHOKE ignores sustain", NULL);

    evs[0] = mk_ev(0, PL_MIDIIN_SUSTAIN, 1, 0, 0, 0, 0, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    actAfterSustainOff = ui.activeVoices;
    heldAfterSustainOff = ui.midiInHeldVoices;
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "active=%d held=%d overflow=%d", actAfterSustainOff,
                 heldAfterSustainOff, ui.voiceLimitOverflow);
        check(actAfterSustainOff == 0 && heldAfterSustainOff == 0,
              "MI6c sustain release clears notes", detail);
    }
    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/* MI7 Full 5-step Round-Trip (WP-87a Out -> WP-87b In)                     */
/* ------------------------------------------------------------------------- */
static PL_MidiInEvent translate_out_to_in(const PL_MidiEvent* me, int offset)
{
    PL_MidiInEvent e;
    memset(&e, 0, sizeof(e));
    e.sampleOffset = offset;
    e.channel = me->channel;
    if (me->type == PL_MIDI_NOTE_ON && me->velocity > 0) {
        e.type = PL_MIDIIN_NOTE_ON;
        e.note = me->note;
        e.velocity = me->velocity;
    } else if (me->type == PL_MIDI_NOTE_ON || me->type == PL_MIDI_NOTE_OFF) {
        e.type = PL_MIDIIN_NOTE_OFF;
        e.note = me->note;
    } else if (me->type == PL_MIDI_PITCH_BEND) {
        e.type = PL_MIDIIN_PITCH_BEND;
        e.value = me->bend14;
    } else if (me->type == PL_MIDI_CHANNEL_PRESSURE) {
        e.type = PL_MIDIIN_CHANNEL_PRESSURE;
        e.value = me->velocity;
    } else if (me->type == PL_MIDI_CC) {
        e.type = PL_MIDIIN_CC;
        e.note = me->note;
        e.value = me->velocity;
    } else if (me->type == PL_MIDI_ALL_NOTES_OFF) {
        e.type = PL_MIDIIN_ALL_NOTES_OFF;
    } else if (me->type == PL_MIDI_ALL_SOUND_OFF) {
        e.type = PL_MIDIIN_ALL_NOTES_OFF;
    } else {
        e.type = 0;
    }
    return e;
}

static void test_mi7(void)
{
    PL_ParamBlock pbA, pbB;
    PL_Instance *a, *b;
    float in[256], outA[256], outB[256];
    PL_MidiOutEvent oevA[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_MidiInEvent bIn[PL_INSTANCE_MAX_IN_EVENTS];
    PL_MidiOutEvent oevB[PL_INSTANCE_MAX_OUT_EVENTS];
    double phase = 0.0;
    int bi, nO = 0, maxActiveB = 0, sawFactor = 0, allFinite = 1;
    double sumSqB = 0.0;
    long samplesB = 0;
    PL_UiState uiB;
    int rtViol;
    int rtLock;

    printf("\n[MI7] Full 5-step Round-Trip (WP-87a Out -> WP-87b In)\n");
    init_params(&pbA);
    pbA.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_CHORD;
    pbA.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
    pbA.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
    pbA.value[PL_PARAM_A4] = 440.0f;
    pbA.value[PL_PARAM_ENGINE_MOTOR] = 3.0f;
    pbA.value[PL_PARAM_HARMONY_VOICING] = 16.0f; /* Big Choir (8v) */
    pbA.value[PL_PARAM_HARMONY_CHORD_HOLD] = 0.0f;
    pbA.value[PL_PARAM_HARMONY_TRACK] = 100.0f;
    pbA.value[PL_PARAM_MAX_VOICES] = 16.0f;
    pbA.value[PL_PARAM_DRY_WET] = 100.0f;
    pbA.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
    pbA.value[PL_PARAM_MIDI_OUT_MODE] = (float)PL_MIDI_OUT_MODE_VOICES_MPE;
    pbA.value[PL_PARAM_MPE_OUT_BEND_RANGE] = 48.0f;
    pbA.value[PL_PARAM_HUMANIZE_AMOUNT] = 40.0f;

    setup_poly(&pbB, 3, 16, PL_MPE_IN_MODE_48ST);
    pbB.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
    pbB.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
    pbB.value[PL_PARAM_A4] = 440.0f;
    pbB.value[PL_PARAM_HARMONY_TRACK] = 100.0f;
    pbB.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;

    a = pl_instance_create();
    b = pl_instance_create();
    if (a == NULL || b == NULL) {
        check(0, "MI7.setup", "instances");
        if (a) pl_instance_destroy(&a);
        if (b) pl_instance_destroy(&b);
        return;
    }
    pl_instance_set_midi_out_poly_expr_16(a, 1);
    if (pl_instance_prepare(a, (double)MI_SR, 256, 1, 1, &pbA) != 0 ||
        pl_instance_prepare(b, (double)MI_SR, 256, 1, 1, &pbB) != 0) {
        check(0, "MI7.prepare", "prepare failed");
        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
        return;
    }
    pl_instance_service(a);
    pl_instance_service(a);
    pl_instance_service(b);
    pl_instance_service(b);

    pl_rt_guard_reset();
    pl_rt_guard_enter("mi7 roundtrip");
    for (bi = 0; bi < 260; ++bi) {
        PL_MidiInEvent aEvs[4];
        int aNev = 0;
        int i, nb = 0;
        fill_vocal(in, 256, 220.0, &phase);
        if (bi == 2) {
            aEvs[aNev++] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 0, 0.0f);
            aEvs[aNev++] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 64, 100, 0, 0, 0.0f);
            aEvs[aNev++] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 67, 100, 0, 0, 0.0f);
        } else if (bi == 182) {
            aEvs[aNev++] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 60, 0, 0, 0, 0.0f);
            aEvs[aNev++] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 64, 0, 0, 0, 0.0f);
            aEvs[aNev++] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 67, 0, 0, 0, 0.0f);
        }
        run_block(a, &pbA, in, outA, 256, aEvs, aNev, oevA, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        if (!all_finite(outA, 256)) allFinite = 0;
        for (i = 0; i < nO && nb < PL_INSTANCE_MAX_IN_EVENTS; ++i) {
            int off = oevA[i].sampleOffset;
            PL_MidiInEvent e;
            if (off < 0) off = 0;
            if (off >= 256) off = 255;
            e = translate_out_to_in(&oevA[i].event, off);
            if (e.type != 0) bIn[nb++] = e;
        }
        run_block(b, &pbB, in, outB, 256, bIn, nb, oevB, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        if (!all_finite(outB, 256)) allFinite = 0;
        {
            int k;
            for (k = 0; k < 256; ++k)
                sumSqB += (double)outB[k] * (double)outB[k];
            samplesB += 256;
        }
        if ((bi % 8) == 0) {
            PL_UiState uiNow;
            int v;
            pl_instance_get_ui(b, &uiNow);
            if (uiNow.activeVoices > maxActiveB) maxActiveB = uiNow.activeVoices;
            for (v = 0; v < PL_MAX_VOICES; ++v) {
                if (uiNow.voiceState[v] != PL_VOICE_IDLE) {
                    if (!(uiNow.voiceFactor[v] > 0.0f) || !isfinite(uiNow.voiceFactor[v]))
                        allFinite = 0;
                    else
                        sawFactor = 1;
                }
            }
        }
    }
    pl_rt_guard_exit();
    rtViol = pl_rt_guard_violation_count();
    rtLock = pl_rt_guard_lock_count();
    pl_instance_get_ui(b, &uiB);
    {
        const double rmsB = (samplesB > 0) ? sqrt(sumSqB / (double)samplesB) : 0.0;
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "maxActiveB=%d rmsB=%.4f activeEnd=%d heldEnd=%d zone=%d rt=%d/%d", maxActiveB,
                 rmsB, uiB.activeVoices, uiB.midiInHeldVoices, uiB.mpeInZoneActive, rtViol, rtLock);
        check(maxActiveB >= 2 && sawFactor && allFinite && rmsB > 1.0e-4,
              "MI7a B tracks harmony voices, finite non-silent audio", detail);
        check(uiB.activeVoices == 0 && uiB.midiInHeldVoices == 0 && uiB.voiceLimitOverflow == 0 &&
                  uiB.mpeInZoneActive == 1,
              "MI7b 0 stuck notes after release, MPE zone active", detail);
        check(rtViol == 0 && rtLock == 0, "MI7c RT-Guard 0 violations", detail);
    }
    pl_instance_destroy(&a);
    pl_instance_destroy(&b);
}

/* ------------------------------------------------------------------------- */
/* MI8 Max-Voices overflow warning telemetry                                */
/* ------------------------------------------------------------------------- */
static void test_mi8(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[256], out[256];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_MidiInEvent evs[16];
    int nO = 0, bi, i;
    double phase = 0.0;
    PL_UiState ui;

    printf("\n[MI8] Max-Voices overflow warning telemetry\n");
    setup_poly(&pb, 3, 4, PL_MPE_IN_MODE_AUTO);
    inst = make_instance(&pb, 256);
    if (inst == NULL) {
        check(0, "MI8.setup", "instance");
        return;
    }
    for (i = 0; i < 6; ++i)
        evs[i] = mk_ev(i, PL_MIDIIN_NOTE_ON, 1, 60 + i, 100, 0, i + 1, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 6, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    pl_instance_get_ui(inst, &ui);
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "held=%d overflow=%d active=%d", ui.midiInHeldVoices,
                 ui.voiceLimitOverflow, ui.activeVoices);
        check(ui.midiInHeldVoices == 6 && ui.voiceLimitOverflow == 2,
              "MI8a 6 CLAP notes / 4 max -> held 6, overflow 2", detail);
    }

    for (i = 0; i < 3; ++i)
        evs[i] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 60 + i, 0, 0, i + 1, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 3, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    pl_instance_get_ui(inst, &ui);
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "held=%d overflow=%d", ui.midiInHeldVoices,
                 ui.voiceLimitOverflow);
        check(ui.midiInHeldVoices == 3 && ui.voiceLimitOverflow == 2,
              "MI8b overflow holds briefly after release", detail);
    }
    for (bi = 0; bi < 300; ++bi) {
        memset(in, 0, sizeof(in));
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "held=%d overflow=%d", ui.midiInHeldVoices,
                 ui.voiceLimitOverflow);
        check(ui.midiInHeldVoices == 3 && ui.voiceLimitOverflow == 0,
              "MI8c overflow clears after > 1.6 s", detail);
    }
    evs[0] = mk_ev(0, PL_MIDIIN_ALL_NOTES_OFF, 1, 0, 0, 0, 0, 0.0f);
    run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    pl_instance_destroy(&inst);

    /* MPE channel scoping. */
    setup_poly(&pb, 3, 4, PL_MPE_IN_MODE_48ST);
    inst = make_instance(&pb, 256);
    if (inst != NULL) {
        for (i = 0; i < 6; ++i)
            evs[i] = mk_ev(i, PL_MIDIIN_NOTE_ON, 2 + i, 60 + i, 100, 0, 0, 0.0f);
        memset(in, 0, sizeof(in));
        run_block(inst, &pb, in, out, 256, evs, 6, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        pl_instance_get_ui(inst, &ui);
        {
            char detail[128];
            snprintf(detail, sizeof(detail), "held=%d overflow=%d zone=%d", ui.midiInHeldVoices,
                     ui.voiceLimitOverflow, ui.mpeInZoneActive);
            check(ui.midiInHeldVoices == 6 && ui.voiceLimitOverflow == 2 && ui.mpeInZoneActive == 1,
                  "MI8d 6 MPE member notes / 4 max -> overflow 2", detail);
        }
        evs[0] = mk_ev(0, PL_MIDIIN_ALL_NOTES_OFF, 1, 0, 0, 0, 0, 0.0f);
        run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        pl_instance_destroy(&inst);
    } else {
        check(0, "MI8d.setup", "instance");
    }

    /* Max Voices = 8 with 6 notes -> no overflow. */
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    inst = make_instance(&pb, 256);
    if (inst != NULL) {
        for (i = 0; i < 6; ++i)
            evs[i] = mk_ev(i, PL_MIDIIN_NOTE_ON, 1, 60 + i, 100, 0, i + 1, 0.0f);
        memset(in, 0, sizeof(in));
        run_block(inst, &pb, in, out, 256, evs, 6, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        pl_instance_get_ui(inst, &ui);
        {
            char detail[128];
            snprintf(detail, sizeof(detail), "held=%d overflow=%d active=%d", ui.midiInHeldVoices,
                     ui.voiceLimitOverflow, ui.activeVoices);
            check(ui.midiInHeldVoices == 6 && ui.voiceLimitOverflow == 0,
                  "MI8e Max Voices 8 with 6 notes -> overflow 0", detail);
        }
        evs[0] = mk_ev(0, PL_MIDIIN_ALL_NOTES_OFF, 1, 0, 0, 0, 0, 0.0f);
        run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        pl_instance_destroy(&inst);
    } else {
        check(0, "MI8e.setup", "instance");
    }
}

/* ------------------------------------------------------------------------- */
/* MI9 MIDI Mono with CLAP/MPE tuning + NOTE_BRIGHTNESS no-op               */
/* ------------------------------------------------------------------------- */
static void test_mi9(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[240], out[240];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_MidiInEvent evs[4];
    int nO = 0, bi;
    double phase = 0.0;
    PL_UiState ui;
    float f0, fTuned, fAfterBright;
    int finite = 1;

    printf("\n[MI9] MIDI Mono with CLAP/MPE tuning + NOTE_BRIGHTNESS no-op\n");
    init_params(&pb);
    pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_MONO;
    pb.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
    pb.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
    pb.value[PL_PARAM_A4] = 440.0f;
    pb.value[PL_PARAM_ENGINE_MOTOR] = 3.0f;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_MPE_IN_MODE] = (float)PL_MPE_IN_MODE_AUTO;
    inst = make_instance(&pb, 240);
    if (inst == NULL) {
        check(0, "MI9.setup", "instance");
        return;
    }
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 1, 0.0f);
    fill_sine(in, 240, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 240, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 240, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 240, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    f0 = find_voice_factor_for_note(&ui, 60);
    if (ui.voiceFactor[0] > 0.0f) f0 = ui.voiceFactor[0];

    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_TUNING, 1, 60, 0, 0, 1, 7.0f);
    fill_sine(in, 240, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 240, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 240, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 240, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    fTuned = ui.voiceFactor[0];
    check(ui.activeVoices == 1 && fabs(cents_err(f0, expected_factor(60, 0.0))) <= 10.0 &&
              fabs(cents_err(fTuned, expected_factor(60, 7.0))) <= 50.0,
          "MI9a NOTE_TUNING shifts active MIDI Mono voice", NULL);

    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_BRIGHTNESS, 1, 60, 0, 0, 1, 0.5f);
    fill_sine(in, 240, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 240, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 5; ++bi) {
        fill_sine(in, 240, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 240, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        if (!all_finite(out, 240)) finite = 0;
    }
    pl_instance_get_ui(inst, &ui);
    fAfterBright = ui.voiceFactor[0];
    check(finite && fabs(cents_err(fAfterBright, (double)fTuned)) <= 1.0,
          "MI9b NOTE_BRIGHTNESS accepted, no NaN/crash/drift", NULL);
    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/* MI10 RT-Guard & event-storm safety                                       */
/* ------------------------------------------------------------------------- */
static void test_mi10(void)
{
    static const int kBlocks[3] = {64, 256, 1024};
    int biSize;

    printf("\n[MI10] RT-Guard & event-storm safety\n");
    for (biSize = 0; biSize < 3; ++biSize) {
        const int block = kBlocks[biSize];
        PL_ParamBlock pb;
        PL_Instance* inst;
        float in[1024], out[1024];
        PL_MidiInEvent evs[PL_INSTANCE_MAX_IN_EVENTS];
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        double phase = 0.0;
        int nO = 0, bi, i, finite = 1, rtViol, rtLock;
        PL_UiState ui;
        char id[32];

        setup_poly(&pb, 3, 16, PL_MPE_IN_MODE_AUTO);
        inst = make_instance(&pb, block);
        if (inst == NULL) {
            check(0, "MI10.setup", "instance created");
            continue;
        }
        pl_rt_guard_reset();
        pl_rt_guard_enter("mi10 storm");
        for (bi = 0; bi < 16; ++bi) {
            int n = 0;
            fill_sine(in, block, 220.0, 0.30f, &phase);
            if (bi == 0) {
                for (i = 0; i < 16; ++i) {
                    int off = (i * block) / 16;
                    if (off >= block) off = block - 1;
                    evs[n++] = mk_ev(off, PL_MIDIIN_NOTE_ON, 1, 48 + i, 100, 0, i + 1, 0.0f);
                }
            }
            for (i = n; i < PL_INSTANCE_MAX_IN_EVENTS; ++i) {
                const int k = i - n;
                const int v = k & 15;
                int off = (k * block) / PL_INSTANCE_MAX_IN_EVENTS;
                if (off >= block) off = block - 1;
                if ((k & 1) == 0) {
                    evs[n++] = mk_ev(off, PL_MIDIIN_NOTE_TUNING, 1, 48 + v, 0, 0, v + 1,
                                     (float)((k % 24) - 12));
                } else {
                    evs[n++] = mk_ev(off, PL_MIDIIN_NOTE_PRESSURE, 1, 48 + v, 0, 0, v + 1,
                                     (float)(k % 100) / 100.0f);
                }
            }
            run_block(inst, &pb, in, out, block, evs, n, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
            if (!all_finite(out, block)) finite = 0;
        }
        {
            PL_MidiInEvent offEv;
            memset(&offEv, 0, sizeof(offEv));
            offEv.type = PL_MIDIIN_ALL_NOTES_OFF;
            offEv.channel = 1;
            fill_sine(in, block, 220.0, 0.30f, &phase);
            run_block(inst, &pb, in, out, block, &offEv, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
            if (!all_finite(out, block)) finite = 0;
        }
        for (bi = 0; bi < 20; ++bi) {
            memset(in, 0, sizeof(in));
            run_block(inst, &pb, in, out, block, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
            if (!all_finite(out, block)) finite = 0;
        }
        pl_instance_request_panic(inst);
        for (bi = 0; bi < 10; ++bi) {
            memset(in, 0, sizeof(in));
            run_block(inst, &pb, in, out, block, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
            if (!all_finite(out, block)) finite = 0;
        }
        pl_rt_guard_exit();
        rtViol = pl_rt_guard_violation_count();
        rtLock = pl_rt_guard_lock_count();
        pl_instance_get_ui(inst, &ui);
        snprintf(id, sizeof(id), "MI10 block=%d", block);
        check(finite && rtViol == 0 && rtLock == 0 && ui.activeVoices == 0 &&
                  ui.midiInHeldVoices == 0,
              id, "0 alloc/locks/logs, finite, 0 stuck notes");
        pl_instance_destroy(&inst);
    }
}

/* ------------------------------------------------------------------------- */
/* MI11 Bitwig wildcard NOTE_OFF (note_id = -1) & overlapping same-key chord */
/* ------------------------------------------------------------------------- */
static void test_mi11(void)
{
    static const int kChordA[8] = {41, 48, 53, 57, 60, 65, 69, 72};
    /* 6 middle notes stay on the EXACT same key; only lowest and highest change. */
    static const int kChordB[8] = {36, 48, 53, 57, 60, 65, 69, 76};
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[256], out[256];
    PL_MidiInEvent evs[32];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    double phase = 0.0;
    int nO = 0, i, bi, chord;
    int32_t nextNid = 1;
    PL_UiState ui;

    printf("\n[MI11] Bitwig wildcard NOTE_OFF & overlapping same-key chord\n");
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    inst = make_instance(&pb, 256);
    if (inst == NULL) {
        check(0, "MI11.setup", "instance created");
        return;
    }

    /* 1. Start Chord A with CLAP note_id > 0 across channels 1..8. */
    for (i = 0; i < 8; ++i)
        evs[i] = mk_ev(0, PL_MIDIIN_NOTE_ON, i + 1, kChordA[i], 100, 0, nextNid++, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 8, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 6; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }

    /* 2. Start Chord B BEFORE Chord A's wildcard NOTE_OFF (noteId == 0) arrives:
     *    the 6 overlapping same-key voices MUST survive (only Chord A released). */
    for (i = 0; i < 8; ++i)
        evs[i] = mk_ev(0, PL_MIDIIN_NOTE_ON, i + 1, kChordB[i], 100, 0, nextNid++, 0.0f);
    for (i = 0; i < 8; ++i)
        evs[8 + i] = mk_ev(4, PL_MIDIIN_NOTE_OFF, i + 1, kChordA[i], 0, 0, 0, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 16, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 12; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    check(ui.activeVoices == 8 && ui.midiInHeldVoices == 8, "MI11.overlap",
          "all 8 new voices survive wildcard NOTE_OFF of overlapping chord");

    /* 3. Release Chord B with wildcard NOTE_OFF, then cycle 6 more chords
     *    (56 notes > 32 table cap) and confirm ZERO zombie leak in polyTracked. */
    for (i = 0; i < 8; ++i)
        evs[i] = mk_ev(0, PL_MIDIIN_NOTE_OFF, i + 1, kChordB[i], 0, 0, 0, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 8, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);

    for (chord = 0; chord < 6; ++chord) {
        for (i = 0; i < 8; ++i)
            evs[i] = mk_ev(0, PL_MIDIIN_NOTE_ON, i + 1, kChordA[i], 100, 0, nextNid++, 0.0f);
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, evs, 8, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        for (i = 0; i < 8; ++i)
            evs[i] = mk_ev(0, PL_MIDIIN_NOTE_OFF, i + 1, kChordA[i], 0, 0, 0, 0.0f);
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, evs, 8, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    /* Run > 1.6 s to let any overflow hold expire cleanly. */
    for (bi = 0; bi < 340; ++bi) {
        memset(in, 0, sizeof(in));
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    check(ui.midiInHeldVoices == 0 && ui.voiceLimitOverflow == 0 && ui.activeVoices == 0,
          "MI11.no_zombie", "0 held, 0 overflow, 0 active after 56 wildcard-released CLAP notes");

    /* 4. Wildcard NOTE_CHOKE (all channels, all keys) clears everything. */
    for (i = 0; i < 4; ++i)
        evs[i] = mk_ev(0, PL_MIDIIN_NOTE_ON, i + 1, 55 + i * 3, 100, 0, nextNid++, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 4, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_CHOKE, 0, -1, 0, 0, 0, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 1, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 30; ++bi) {
        memset(in, 0, sizeof(in));
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    check(ui.midiInHeldVoices == 0 && ui.activeVoices == 0, "MI11.wildcard_choke",
          "wildcard CLAP NOTE_CHOKE releases all voices cleanly");

    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/* MI12 MIDI Chord cold-start must not emit 8 dummy key=69 notes on MPE Out */
/* ------------------------------------------------------------------------- */
static void test_mi12(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[256], out[256];
    PL_MidiInEvent evs[3];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    double phase = 0.0;
    int nO = 0, bi, k;
    int key69CountInBlock = 0;
    int maxKey69Simultaneous = 0;
    int realNotesSeen = 0;

    printf("\n[MI12] MIDI Chord cold-start does not emit dummy key=69 burst\n");
    init_params(&pb);
    pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_CHORD;
    pb.value[PL_PARAM_HARMONY_VOICING] = 16.0f; /* Big Choir (8v) */
    pb.value[PL_PARAM_MAX_VOICES] = 8.0f;
    pb.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
    pb.value[PL_PARAM_MIDI_OUT_MODE] = (float)PL_MIDI_OUT_MODE_VOICES_MPE;
    pb.value[PL_PARAM_MPE_OUT_BEND_RANGE] = 48.0f;

    inst = make_instance(&pb, 256);
    if (inst == NULL) {
        check(0, "MI12.setup", "instance created");
        return;
    }
    pl_instance_set_midi_out_poly_expr_16(inst, 1);

    /* C major chord (C3/E3/G3 — note 69 A4 is NOT in C major!). */
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 48, 100, 0, 0, 0.0f);
    evs[1] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 52, 100, 0, 0, 0.0f);
    evs[2] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 55, 100, 0, 0, 0.0f);

    for (bi = 0; bi < 80; ++bi) {
        fill_sine(in, 256, 261.63, 0.30f, &phase); /* C4 */
        run_block(inst, &pb, in, out, 256, (bi == 2) ? evs : NULL, (bi == 2) ? 3 : 0, oev,
                  PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        key69CountInBlock = 0;
        for (k = 0; k < nO; ++k) {
            if (oev[k].event.type == PL_MIDI_NOTE_ON && oev[k].event.velocity > 0) {
                realNotesSeen++;
                if (oev[k].event.note == 69) key69CountInBlock++;
            }
        }
        if (key69CountInBlock > maxKey69Simultaneous) maxKey69Simultaneous = key69CountInBlock;
    }
    {
        PL_UiState uiEnd;
        char msg[160];
        pl_instance_get_ui(inst, &uiEnd);
        snprintf(msg, sizeof(msg),
                 "realNotes=%d maxKey69=%d voiced=%d active=%d chordRoot=%d mpeAct=%d",
                 realNotesSeen, maxKey69Simultaneous, uiEnd.voiced, uiEnd.activeVoices,
                 uiEnd.chordRootPc, uiEnd.midiOutActiveVoices);
        check(realNotesSeen >= 8 && maxKey69Simultaneous == 0, "MI12.no_dummy_69", msg);
    }

    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/* MI13 Expression-only overflow must NOT panic                             */
/* ------------------------------------------------------------------------- */
static void test_mi13(void)
{
    static const int kNotes[8] = {48, 50, 52, 53, 55, 57, 59, 60};
    const int nExprEv = PL_INSTANCE_MAX_IN_EVENTS + 180;
    const int nOnEv = PL_INSTANCE_MAX_IN_EVENTS + 40;
    PL_ParamBlock pb;
    PL_Instance* inst;
    static float in[512], out[512];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    static PL_MidiInEvent exprEv[PL_INSTANCE_MAX_IN_EVENTS + 180];
    static PL_MidiInEvent onEv[PL_INSTANCE_MAX_IN_EVENTS + 40];
    double phase = 0.0;
    int nO = 0, bi, i, finite = 1, nonSilent = 0;
    unsigned long long drop0, drop1;
    PL_UiState ui;
    double f1, exp1;

    printf("\n[MI13] Expression-only overflow keeps voices (no panic)\n");
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    inst = make_instance(&pb, 512);
    if (inst == NULL) {
        check(0, "MI13.setup", "instance created");
        return;
    }

    /* 1. Start 8 CLAP voices. */
    for (i = 0; i < 8; ++i)
        onEv[i] = mk_ev(0, PL_MIDIIN_NOTE_ON, i + 1, kNotes[i], 100, 0, i + 1, 0.0f);
    fill_sine(in, 512, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 512, onEv, 8, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 512, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 512, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    check(ui.activeVoices == 8 && ui.midiInHeldVoices == 8, "MI13.start",
          "8 CLAP voices active and held");

    /* 2. PL_INSTANCE_MAX_IN_EVENTS + 180 expression events in ONE block; the
     *    final event is a +2 st tuning for voice 1 and must survive. */
    for (i = 0; i < nExprEv; ++i) {
        const int v = i & 7;
        if (i == nExprEv - 1)
            exprEv[i] = mk_ev(0, PL_MIDIIN_NOTE_TUNING, 1, kNotes[0], 0, 0, 1, 2.0f);
        else if ((i % 3) == 0)
            exprEv[i] = mk_ev(0, PL_MIDIIN_NOTE_TUNING, v + 1, kNotes[v], 0, 0, v + 1, 0.5f);
        else if ((i % 3) == 1)
            exprEv[i] = mk_ev(0, PL_MIDIIN_NOTE_PRESSURE, v + 1, kNotes[v], 0, 0, v + 1, 0.4f);
        else
            exprEv[i] = mk_ev(0, PL_MIDIIN_NOTE_BRIGHTNESS, v + 1, kNotes[v], 0, 0, v + 1, 0.6f);
    }
    drop0 = pl_instance_dropped_events(inst, PL_EVENT_MIDI_IN);
    fill_sine(in, 512, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 512, exprEv, nExprEv, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    if (!all_finite(out, 512)) finite = 0;
    drop1 = pl_instance_dropped_events(inst, PL_EVENT_MIDI_IN);
    pl_instance_get_ui(inst, &ui);
    check(drop1 > drop0, "MI13.drops", "PL_EVENT_MIDI_IN drop counter increments");
    check(ui.activeVoices == 8 && ui.midiInHeldVoices == 8, "MI13.no_panic",
          "expression-only overflow: 8 active / 8 held, no panic");

    /* 3. Following blocks stay finite/non-silent; voice 1 tracks +2 st. */
    for (bi = 0; bi < 12; ++bi) {
        double sum = 0.0;
        fill_sine(in, 512, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 512, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        if (!all_finite(out, 512)) finite = 0;
        for (i = 0; i < 512; ++i)
            sum += (double)out[i] * (double)out[i];
        if (sqrt(sum / 512.0) > 1.0e-4) nonSilent++;
    }
    pl_instance_get_ui(inst, &ui);
    f1 = find_voice_factor_for_note(&ui, kNotes[0]);
    exp1 = expected_factor(kNotes[0], 2.0);
    {
        char detail[160];
        snprintf(detail, sizeof(detail), "finite=%d nonSilent=%d centsErr=%.2f active=%d held=%d",
                 finite, nonSilent, cents_err(f1, exp1), ui.activeVoices, ui.midiInHeldVoices);
        check(finite && nonSilent == 12 && fabs(cents_err(f1, exp1)) <= 10.0, "MI13.audio", detail);
    }

    /* 4. Non-expression overflow (MAX + 40 NOTE_ON) MUST still safety-panic. */
    for (i = 0; i < nOnEv; ++i) {
        const int v = i & 7;
        onEv[i] = mk_ev(0, PL_MIDIIN_NOTE_ON, v + 1, 40 + (i % 24), 100, 0, 1000 + i, 0.0f);
    }
    fill_sine(in, 512, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 512, onEv, nOnEv, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    pl_instance_get_ui(inst, &ui);
    check(ui.midiInHeldVoices == 0, "MI13.nonexpr_panic",
          "non-expression overflow still triggers safety panic (0 held)");
    for (bi = 0; bi < 20; ++bi) {
        memset(in, 0, sizeof(in));
        run_block(inst, &pb, in, out, 512, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        if (!all_finite(out, 512)) finite = 0;
    }
    pl_instance_get_ui(inst, &ui);
    check(ui.activeVoices == 0 && ui.midiInHeldVoices == 0 && finite, "MI13.nonexpr_clear",
          "no hanging notes after non-expression overflow panic");

    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/* MI14 Same-sample ON-before-OFF chord transitions + reattach startOrder    */
/* ------------------------------------------------------------------------- */
static void test_mi14(void)
{
    static const int kOld[8] = {36, 48, 53, 57, 60, 65, 69, 72};
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[256], out[256];
    PL_MidiInEvent evs[16];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    double phase = 0.0;
    int nO = 0, i, bi, has36 = 0;
    PL_UiState ui;

    printf("\n[MI14] Same-sample ON-before-OFF chord transition + reattach\n");
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    inst = make_instance(&pb, 256);
    if (inst == NULL) {
        check(0, "MI14.setup", "instance created");
        return;
    }

    /* 1. Start 8 CLAP voices (chord A). */
    for (i = 0; i < 8; ++i)
        evs[i] = mk_ev(0, PL_MIDIIN_NOTE_ON, i + 1, kOld[i], 100, 0, i + 1, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 8, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 10; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    check(ui.activeVoices == 8 && ui.midiInHeldVoices == 8, "MI14.start",
          "8 CLAP voices active and held");

    /* 2. Same-sample transition matching Amazing Grace t=4.402s:
     *    reattach pairs on c1..c3, ON(new) before OFF(old) on c4..c8. */
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 36, 0, 0, 1, 0.0f);
    evs[1] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 36, 100, 0, 9, 0.0f);
    evs[2] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 2, 48, 0, 0, 2, 0.0f);
    evs[3] = mk_ev(0, PL_MIDIIN_NOTE_ON, 2, 48, 100, 0, 10, 0.0f);
    evs[4] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 3, 53, 0, 0, 3, 0.0f);
    evs[5] = mk_ev(0, PL_MIDIIN_NOTE_ON, 3, 53, 100, 0, 11, 0.0f);
    evs[6] = mk_ev(0, PL_MIDIIN_NOTE_ON, 4, 60, 100, 0, 12, 0.0f);
    evs[7] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 4, 57, 0, 0, 4, 0.0f);
    evs[8] = mk_ev(0, PL_MIDIIN_NOTE_ON, 5, 65, 100, 0, 13, 0.0f);
    evs[9] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 5, 60, 0, 0, 5, 0.0f);
    evs[10] = mk_ev(0, PL_MIDIIN_NOTE_ON, 6, 69, 100, 0, 14, 0.0f);
    evs[11] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 6, 65, 0, 0, 6, 0.0f);
    evs[12] = mk_ev(0, PL_MIDIIN_NOTE_ON, 7, 72, 100, 0, 15, 0.0f);
    evs[13] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 7, 69, 0, 0, 7, 0.0f);
    evs[14] = mk_ev(0, PL_MIDIIN_NOTE_ON, 8, 77, 100, 0, 16, 0.0f);
    evs[15] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 8, 72, 0, 0, 8, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 16, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (bi = 0; bi < 30; ++bi) {
        fill_sine(in, 256, 220.0, 0.30f, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    pl_instance_get_ui(inst, &ui);
    for (i = 0; i < PL_MAX_VOICES; ++i)
        if (ui.voiceNote[i] == 36 &&
            (ui.voiceState[i] == PL_VOICE_ACTIVE || ui.voiceState[i] == PL_VOICE_PRIMING ||
             ui.voiceState[i] == PL_VOICE_RELEASING))
            has36 = 1;
    {
        char detail[160];
        snprintf(detail, sizeof(detail), "active=%d held=%d has36=%d", ui.activeVoices,
                 ui.midiInHeldVoices, has36);
        check(ui.midiInHeldVoices == 8 && ui.activeVoices == 8 && has36, "MI14.transition", detail);
    }
    pl_instance_destroy(&inst);

    /* 3. Zero-length note guard (same-sample ON + OFF, same identity). */
    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    inst = make_instance(&pb, 256);
    if (inst == NULL) {
        check(0, "MI14b.setup", "instance created");
        return;
    }
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 60, 100, 0, 99, 0.0f);
    evs[1] = mk_ev(0, PL_MIDIIN_NOTE_OFF, 1, 60, 0, 0, 99, 0.0f);
    fill_sine(in, 256, 220.0, 0.30f, &phase);
    run_block(inst, &pb, in, out, 256, evs, 2, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    pl_instance_get_ui(inst, &ui);
    check(ui.midiInHeldVoices == 0, "MI14.zero_length",
          "same-sample ON/OFF same identity is not reordered (0 held)");
    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/* MI15 Cold-start Formant=Preserve has no 200-ms direct-path glitch         */
/* ------------------------------------------------------------------------- */
static double mi15_centroid_proxy(const float* a, int n)
{
    double sxx = 0.0, sdd = 0.0;
    int i;
    if (a == NULL || n < 2) return 0.0;
    for (i = 1; i < n; ++i) {
        const double d = (double)a[i] - (double)a[i - 1];
        sxx += (double)a[i] * (double)a[i];
        sdd += d * d;
    }
    if (sxx <= 1.0e-12) return 0.0;
    return sqrt(sdd / sxx);
}

static void mi15_run(int formantMode, double* earlyOut, double* steadyOut, int* finiteOut,
                     double* earlyPeakOut, double* earlyDiffOut, double* steadyDiffOut)
{
    static float in[256], out[256];
    static float rec[100 * 256];
    PL_ParamBlock pb;
    PL_Instance* inst;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_MidiInEvent evs[8];
    double phase = 0.0;
    int nO = 0, bi, i, k;

    *earlyOut = 0.0;
    *steadyOut = 0.0;
    *finiteOut = 0;
    *earlyPeakOut = 0.0;
    *earlyDiffOut = 0.0;
    *steadyDiffOut = 0.0;

    setup_poly(&pb, 3, 8, PL_MPE_IN_MODE_AUTO);
    pb.value[PL_PARAM_FORMANT_MODE] = (float)formantMode; /* 0=Off, 1=Preserve */
    pb.value[PL_PARAM_FORMANT_MODEL] = 0.0f; /* Classic LPC */
    inst = make_instance(&pb, 256);
    if (inst == NULL) return;
    *finiteOut = 1;

    /* 60 ms of vocal input with zero notes active (idle pre-roll). */
    for (bi = 0; bi < 12; ++bi) {
        fill_vocal(in, 256, 220.0, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    }
    /* Fresh 8-voice chord including a +12 st voice (note 81, A4 fixed ref). */
    evs[0] = mk_ev(0, PL_MIDIIN_NOTE_ON, 1, 81, 100, 0, 1, 0.0f);
    evs[1] = mk_ev(0, PL_MIDIIN_NOTE_ON, 2, 72, 100, 0, 2, 0.0f);
    evs[2] = mk_ev(0, PL_MIDIIN_NOTE_ON, 3, 74, 100, 0, 3, 0.0f);
    evs[3] = mk_ev(0, PL_MIDIIN_NOTE_ON, 4, 76, 100, 0, 4, 0.0f);
    evs[4] = mk_ev(0, PL_MIDIIN_NOTE_ON, 5, 77, 100, 0, 5, 0.0f);
    evs[5] = mk_ev(0, PL_MIDIIN_NOTE_ON, 6, 79, 100, 0, 6, 0.0f);
    evs[6] = mk_ev(0, PL_MIDIIN_NOTE_ON, 7, 84, 100, 0, 7, 0.0f);
    evs[7] = mk_ev(0, PL_MIDIIN_NOTE_ON, 8, 85, 100, 0, 8, 0.0f);
    fill_vocal(in, 256, 220.0, &phase);
    run_block(inst, &pb, in, out, 256, evs, 8, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
    for (i = 0; i < 256; ++i)
        rec[i] = out[i];
    for (bi = 1; bi < 100; ++bi) {
        fill_vocal(in, 256, 220.0, &phase);
        run_block(inst, &pb, in, out, 256, NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nO);
        for (i = 0; i < 256; ++i)
            rec[bi * 256 + i] = out[i];
    }
    for (k = 0; k < 100 * 256; ++k)
        if (!isfinite(rec[k])) *finiteOut = 0;

    {
        double maxPeak = 0.0, maxDiff = 0.0, steadyMaxDiff = 0.0;
        for (k = 1681; k < 5760; ++k) {
            const double a = fabs((double)rec[k]);
            const double d = fabs((double)rec[k] - (double)rec[k - 1]);
            if (a > maxPeak) maxPeak = a;
            if (d > maxDiff) maxDiff = d;
        }
        for (k = 19201; k < 24000; ++k) {
            const double d = fabs((double)rec[k] - (double)rec[k - 1]);
            if (d > steadyMaxDiff) steadyMaxDiff = d;
        }
        *earlyPeakOut = maxPeak;
        *earlyDiffOut = maxDiff;
        *steadyDiffOut = steadyMaxDiff;
    }
    *earlyOut = mi15_centroid_proxy(rec + 1680, 5760 - 1680);
    *steadyOut = mi15_centroid_proxy(rec + 19200, 24000 - 19200);
    pl_instance_destroy(&inst);
}

static void test_mi15(void)
{
    double pEarly = 0.0, pSteady = 0.0, oEarly = 0.0, oSteady = 0.0;
    double pPeak = 0.0, pDiff = 0.0, pSteadyDiff = 0.0;
    double oPeak = 0.0, oDiff = 0.0, oSteadyDiff = 0.0;
    int pFin = 0, oFin = 0;

    printf("\n[MI15] Cold-start Formant=Preserve: no 200-ms direct-path glitch\n");
    mi15_run(1, &pEarly, &pSteady, &pFin, &pPeak, &pDiff, &pSteadyDiff);
    mi15_run(0, &oEarly, &oSteady, &oFin, &oPeak, &oDiff, &oSteadyDiff);
    {
        char detail[220];
        snprintf(detail, sizeof(detail),
                 "P early=%.5f steady=%.5f peak=%.3f diff=%.3f/%.3f | Off early=%.5f steady=%.5f",
                 pEarly, pSteady, pPeak, pDiff, pSteadyDiff, oEarly, oSteady);
        printf("  INFO MI15 %s\n", detail);
        check(pFin && oFin && pEarly > 0.0 && pSteady > 0.0 && oEarly > 0.0 && oSteady > 0.0,
              "MI15.finite", "finite non-silent output in both runs");
        check(pSteady < oSteady * 0.90, "MI15.steady_preserved",
              "steady Preserve has lower spectral centroid than Off");
        check(pEarly < oEarly * 0.90, "MI15.early_preserved",
              "first 40..120 ms is already preserved (not the Off direct path)");
        check(fabs(pEarly - pSteady) < fabs(pEarly - oEarly), "MI15.no_200ms_glitch",
              "early Preserve tracks steady Preserve, not the Off direct path");
        check(pPeak < 1.0 && pSteadyDiff > 0.0 && pDiff <= 3.0 * pSteadyDiff, "MI15.no_click",
              "Preserve onset bounded, no click vs steady state");
    }
}

int main(void)
{
    printf("PitchLab WP-87b MPE/CLAP-In tests (MI1..MI15)\n");
    test_mi1();
    test_mi2();
    test_mi3();
    test_mi4();
    test_mi5();
    test_mi6();
    test_mi7();
    test_mi8();
    test_mi9();
    test_mi10();
    test_mi11();
    test_mi12();
    test_mi13();
    test_mi14();
    test_mi15();
    printf("\n%s (%d Fehler)\n", (g_failures == 0) ? "ALLE TESTS BESTANDEN" : "FEHLER", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
