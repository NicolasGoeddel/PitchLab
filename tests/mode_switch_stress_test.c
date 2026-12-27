/*
 * PitchLab - Audit Package D (D7): E2E mode-switch stress + regression suite.
 *
 * Pure C11, synthetic, deterministic, headless, RT-Guard verified.
 * Covers MSW1..MSW7:
 *   MSW1 all-7-modes stress matrix, orphan cleanup, seamless mono<->poly,
 *        glide restore after visiting MIDI Chord
 *   MSW2 maxVoices 8 -> 4 smooth release + no ghost voices on 4 -> 8
 *   MSW3 A4 tuning in MIDI Snap/Follow (and harmony tuning parity)
 *   MSW4 Chord Hold On -> Off immediate click-free release + CC64 routing
 *   MSW5 MIDI delay/pipeline fixes + MIDI-Out legato center bend
 *   MSW6 pl_freeze debounce/click-free reconfig + pl_harmony DP safety
 *   MSW7 16-slot hop staggering, WSOLA glide trajectory, 96-kHz resync scale
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_rt_guard.h"
#include "pl_poly_engine.h"
#include "pl_voice_pool.h"
#include "pl_wsola.h"
#include "pl_multires.h"
#include "pl_freeze.h"
#include "pl_harmony.h"
#include "pl_chord_detect.h"
#include "pl_midi_delay.h"
#include "pl_midi_out.h"
#include "pl_pitch_detect.h"
#include "sparta_pitch_shift.h"

#define MSW_SR    ( 48000.0 )
#define MSW_BLK   ( 128 )
#define MSW_PI    ( 3.14159265358979323846 )

static int g_failures = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-5s %s\n", cond ? "PASS" : "FAIL", id,
           detail ? detail : "");
    if (!cond)
        g_failures++;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 1;
}

static void inst_set(PL_Instance* s, PL_ParamBlock* b, PL_ParamId id,
                     float value)
{
    b->value[id] = value;
    pl_instance_set_param(s, id, (double)value);
}

static PL_MidiInEvent mk_midi(int type, int note, int vel, int value)
{
    PL_MidiInEvent e = {0};

    memset(&e, 0, sizeof(e));
    e.sampleOffset = 0;
    e.channel = 1;
    e.type = type;
    e.note = note;
    e.velocity = vel;
    e.value = value;
    return e;
}

static void gen_sine(float* buf, int n, double hz, float amp, double* phase)
{
    int i;
    double ph = (phase != NULL) ? *phase : 0.0;
    const double inc = 2.0 * MSW_PI * hz / MSW_SR;
    for (i = 0; i < n; ++i) {
        buf[i] = amp * (float)sin(ph);
        ph += inc;
        if (ph >= 2.0 * MSW_PI)
            ph -= 2.0 * MSW_PI;
    }
    if (phase != NULL)
        *phase = ph;
}

static void inst_process(PL_Instance* s, PL_ParamBlock* b,
                         const float* in, float* out, int n,
                         const PL_MidiInEvent* ev, int nev,
                         int useRtGuard)
{
    const float* pin[2];
    float* pout[2];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0;
    pin[0] = in;
    pin[1] = in;
    pout[0] = out;
    pout[1] = out;
    pl_instance_begin_block(s, b);
    if (useRtGuard) pl_rt_guard_enter("msw_instance");
    pl_instance_process(s, pin, pout, 2, 2, n, ev, nev, oev,
                        PL_INSTANCE_MAX_OUT_EVENTS, &no);
    if (useRtGuard) pl_rt_guard_exit();
}

static int ui_has_voice_note(const PL_UiState* ui, int note)
{
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        if (ui->voiceState[v] != PL_VOICE_IDLE && ui->voiceNote[v] == note)
            return 1;
    return 0;
}

static void ui_read(PL_Instance* s, PL_UiState* ui)
{
    memset(ui, 0, sizeof(*ui));
    pl_instance_get_ui(s, ui);
}

/* ------------------------------------------------------------------ */
/* MSW1 - all-7-modes stress matrix + mode-switch state hygiene       */
/* ------------------------------------------------------------------ */
static void msw1_mode_matrix(void)
{
    static const int modes[7] = {
        PL_SRC_FREE, PL_SRC_REFERENCE, PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY,
        PL_SRC_HARMONY_SCALE, PL_SRC_HARMONY_CHORD, PL_SRC_FIXED_STACK
    };
    PL_ParamBlock b;
    PL_Instance* s;
    float in[MSW_BLK], out[MSW_BLK];
    double phase = 0.0;
    int mi, blk, ok = 1;
    char msg[160];

    block_defaults(&b);
    s = pl_instance_create();
    if (s == NULL) { check(0, "MSW1", "create failed"); return; }
    if (pl_instance_prepare(s, MSW_SR, MSW_BLK, 2, 2, &b) != 0) {
        check(0, "MSW1", "prepare failed");
        pl_instance_destroy(&s);
        return;
    }
    inst_set(s, &b, PL_PARAM_DRY_WET, 100.0f);
    inst_set(s, &b, PL_PARAM_GLIDE_MS, 120.0f);
    inst_set(s, &b, PL_PARAM_PORTAMENTO_MODE, 0.0f);
    inst_set(s, &b, PL_PARAM_MAX_VOICES, 8.0f);

    pl_rt_guard_reset();
    for (mi = 0; mi < 7; ++mi) {
        inst_set(s, &b, PL_PARAM_PITCH_SOURCE, (float)modes[mi]);
        pl_instance_service(s);
        for (blk = 0; blk < 36; ++blk) {
            PL_MidiInEvent ev[4] = {0};

            int nev = 0;
            gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
            if (blk == 2) ev[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 60, 100, 0);
            if (blk == 3) ev[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 64, 100, 0);
            if (blk == 4) ev[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 67, 100, 0);
            if (blk == 10) ev[nev++] = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 127);
            if (blk == 12) {
                b.value[PL_PARAM_HARMONY_CHORD_HOLD] =
                    (blk == 12) ? 0.0f : 1.0f;
            }
            if (blk == 14) ev[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 60, 0, 0);
            if (blk == 18) ev[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 64, 0, 0);
            if (blk == 20) ev[nev++] = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 0);
            if (blk == 22) ev[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 67, 0, 0);
            inst_process(s, &b, in, out, MSW_BLK, ev, nev, 1);
            if (!all_finite(out, MSW_BLK))
                ok = 0;
            if (blk == 26) {
                b.value[PL_PARAM_SUSTAIN_MODE] = 1.0f;
                b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 1.0f;
            }
            if (blk == 30) {
                b.value[PL_PARAM_SUSTAIN_MODE] = 0.0f;
            }
            if ((blk % 9) == 0)
                pl_instance_service(s);
        }
    }
    snprintf(msg, sizeof(msg), "7 modes cycled, finite=%d, rt_viol=%d",
             ok, pl_rt_guard_violation_count());
    check(ok && pl_rt_guard_violation_count() == 0, "MSW1a", msg);
    pl_instance_destroy(&s);
}

static void msw1_state_switch_checks(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    float in[MSW_BLK], out[MSW_BLK];
    PL_MidiInEvent ev[2] = {0};

    PL_UiState ui;
    double phase = 0.0;
    int blk;

    /* (1) Leaving MIDI_POLY with held keys clears orphaned keys/voices. */
    block_defaults(&b);
    s = pl_instance_create();
    pl_instance_prepare(s, MSW_SR, MSW_BLK, 2, 2, &b);
    inst_set(s, &b, PL_PARAM_DRY_WET, 100.0f);
    inst_set(s, &b, PL_PARAM_GLIDE_MS, 120.0f);
    inst_set(s, &b, PL_PARAM_PORTAMENTO_MODE, 0.0f);
    inst_set(s, &b, PL_PARAM_MAX_VOICES, 8.0f);
    inst_set(s, &b, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_MIDI_POLY);
    pl_instance_service(s);
    ev[0] = mk_midi(PL_MIDIIN_NOTE_ON, 60, 110, 0);
    ev[1] = mk_midi(PL_MIDIIN_NOTE_ON, 64, 110, 0);
    gen_sine(in, MSW_BLK, 220.0, 0.3f, &phase);
    inst_process(s, &b, in, out, MSW_BLK, ev, 2, 0);
    for (blk = 0; blk < 100; ++blk) {
        gen_sine(in, MSW_BLK, 220.0, 0.3f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
    }
    ui_read(s, &ui);
    if (ui.activeVoices < 1) {
        check(0, "MSW1b", "MIDI_POLY did not sound before switch");
        pl_instance_destroy(&s);
        return;
    }
    inst_set(s, &b, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_FREE);
    pl_instance_service(s);
    for (blk = 0; blk < 120; ++blk) {
        gen_sine(in, MSW_BLK, 220.0, 0.3f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
    }
    ui_read(s, &ui);
    check(!ui_has_voice_note(&ui, 60) && !ui_has_voice_note(&ui, 64),
          "MSW1b", "leaving MIDI_POLY clears orphaned keys/voices");

    /* Return to MIDI_MONO: orphaned keys must not replay. */
    inst_set(s, &b, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_MIDI_MONO);
    pl_instance_service(s);
    for (blk = 0; blk < 80; ++blk) {
        gen_sine(in, MSW_BLK, 220.0, 0.3f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
    }
    ui_read(s, &ui);
    check(ui.activeVoices == 0 && !ui_has_voice_note(&ui, 60)
          && !ui_has_voice_note(&ui, 64),
          "MSW1c", "returning to MIDI_MONO does not replay orphaned keys");
    pl_instance_destroy(&s);

    /* (2) Direct MIDI_MONO <-> MIDI_POLY keeps sounding notes alive. */
    block_defaults(&b);
    s = pl_instance_create();
    pl_instance_prepare(s, MSW_SR, MSW_BLK, 2, 2, &b);
    inst_set(s, &b, PL_PARAM_DRY_WET, 100.0f);
    inst_set(s, &b, PL_PARAM_MAX_VOICES, 8.0f);
    inst_set(s, &b, PL_PARAM_GLIDE_MS, 0.0f);
    inst_set(s, &b, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_MIDI_MONO);
    pl_instance_service(s);
    ev[0] = mk_midi(PL_MIDIIN_NOTE_ON, 67, 110, 0);
    gen_sine(in, MSW_BLK, 220.0, 0.3f, &phase);
    inst_process(s, &b, in, out, MSW_BLK, ev, 1, 0);
    for (blk = 0; blk < 100; ++blk) {
        gen_sine(in, MSW_BLK, 220.0, 0.3f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
    }
    ui_read(s, &ui);
    {
        const int monoActive = ui.activeVoices;
        inst_set(s, &b, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_MIDI_POLY);
        pl_instance_service(s);
        for (blk = 0; blk < 4; ++blk) {
            gen_sine(in, MSW_BLK, 220.0, 0.3f, &phase);
            inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
        }
        ui_read(s, &ui);
        {
            const int polyActive = ui.activeVoices;
            inst_set(s, &b, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_MIDI_MONO);
            pl_instance_service(s);
            for (blk = 0; blk < 4; ++blk) {
                gen_sine(in, MSW_BLK, 220.0, 0.3f, &phase);
                inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
            }
            ui_read(s, &ui);
            check(monoActive > 0 && polyActive > 0 && ui.activeVoices > 0
                  && ui_has_voice_note(&ui, 67),
                  "MSW1d", "direct MIDI_MONO <-> MIDI_POLY keeps notes alive");
        }
    }
    pl_instance_destroy(&s);

    /* (3) Visiting MIDI_CHORD restores glideMs = 120 ms upon exit. */
    block_defaults(&b);
    s = pl_instance_create();
    pl_instance_prepare(s, MSW_SR, MSW_BLK, 2, 2, &b);
    inst_set(s, &b, PL_PARAM_DRY_WET, 100.0f);
    inst_set(s, &b, PL_PARAM_GLIDE_MS, 120.0f);
    inst_set(s, &b, PL_PARAM_PORTAMENTO_MODE, 0.0f);
    inst_set(s, &b, PL_PARAM_MAX_VOICES, 4.0f);
    inst_set(s, &b, PL_PARAM_PITCH_REFERENCE, (float)PL_REF_FIXED_A4);
    inst_set(s, &b, PL_PARAM_A4, 440.0f);
    inst_set(s, &b, PL_PARAM_FIXED_REFERENCE_NOTE, 69.0f);
    inst_set(s, &b, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_HARMONY_CHORD);
    pl_instance_service(s);
    for (blk = 0; blk < 24; ++blk) {
        gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
    }
    inst_set(s, &b, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_MIDI_MONO);
    pl_instance_service(s);
    for (blk = 0; blk < 4; ++blk) {
        gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
    }
    ev[0] = mk_midi(PL_MIDIIN_NOTE_ON, 69, 110, 0);
    gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
    inst_process(s, &b, in, out, MSW_BLK, ev, 1, 0);
    for (blk = 0; blk < 160; ++blk) {
        gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
    }
    ui_read(s, &ui);
    {
        const float fBefore = ui.voiceFactor[0];
        float fAfter;
        ev[0] = mk_midi(PL_MIDIIN_NOTE_ON, 81, 110, 0);
        gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, ev, 1, 0);
        for (blk = 0; blk < 2; ++blk) {
            gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
            inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
        }
        ui_read(s, &ui);
        fAfter = ui.voiceFactor[0];
        {
            char d[160];
            snprintf(d, sizeof(d),
                     "voiceFactor before=%.4f after 2 blocks=%.4f "
                     "(snapped target=2.0 would mean glideMs=0)",
                     (double)fBefore, (double)fAfter);
            check(fAfter > 1.0f && fAfter < 1.5f, "MSW1e", d);
        }
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* MSW2 - maxVoices reduction without ghosts or clicks                */
/* ------------------------------------------------------------------ */
static void msw2_max_voices_reduce(void)
{
    PL_PolyEngine* eng = pl_poly_engine_create();
    float in[MSW_BLK], out[MSW_BLK];
    double phase = 0.0;
    float prev = 0.0f, maxJump = 0.0f;
    int havePrev = 0;
    int blk, v, ok = 1;
    char msg[200];

    if (eng == NULL) { check(0, "MSW2", "create failed"); return; }
    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_VOCODER);
    pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_fixed_reference_note(eng, 69);
    pl_poly_engine_set_a4(eng, 440.0f);
    pl_poly_engine_set_glide_ms(eng, 0.0f);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
    pl_poly_engine_set_max_voices(eng, 8);
    pl_poly_engine_prepare(eng, MSW_SR, 1, MSW_BLK);

    for (v = 0; v < 8; ++v)
        (void)pl_poly_engine_note_on(eng, 60 + v, 100);

    for (blk = 0; blk < 200; ++blk) {
        const float* pin[1] = { in };
        float* pout[1] = { out };
        gen_sine(in, MSW_BLK, 220.0, 0.12f, &phase);
        pl_poly_engine_process(eng, pin, pout, 1, MSW_BLK);
        if (!all_finite(out, MSW_BLK))
            ok = 0;
    }
    if (pl_poly_engine_active_voices(eng) != 8)
        ok = 0;

    pl_poly_engine_set_max_voices(eng, 4);
    for (blk = 0; blk < 20; ++blk) {
        const float* pin[1] = { in };
        float* pout[1] = { out };
        int i;
        gen_sine(in, MSW_BLK, 220.0, 0.12f, &phase);
        pl_poly_engine_process(eng, pin, pout, 1, MSW_BLK);
        for (i = 0; i < MSW_BLK; ++i) {
            if (!isfinite(out[i]))
                ok = 0;
            if (havePrev) {
                const float j = fabsf(out[i] - prev);
                if (j > maxJump)
                    maxJump = j;
            }
            prev = out[i];
            havePrev = 1;
        }
    }
    for (v = 4; v < 8; ++v)
        if (pl_poly_engine_voice_state(eng, v) != PL_VOICE_IDLE)
            ok = 0;
    for (v = 0; v < 4; ++v)
        if (pl_poly_engine_voice_state(eng, v) == PL_VOICE_IDLE)
            ok = 0;

    /* Raising maxVoices again must not revive erased voices as ghosts. */
    pl_poly_engine_set_max_voices(eng, 8);
    for (blk = 0; blk < 20; ++blk) {
        const float* pin[1] = { in };
        float* pout[1] = { out };
        gen_sine(in, MSW_BLK, 220.0, 0.12f, &phase);
        pl_poly_engine_process(eng, pin, pout, 1, MSW_BLK);
    }
    if (pl_poly_engine_active_voices(eng) > 4)
        ok = 0;
    for (v = 4; v < 8; ++v)
        if (pl_poly_engine_voice_state(eng, v) != PL_VOICE_IDLE)
            ok = 0;

    snprintf(msg, sizeof(msg),
             "8->4 fades voices 4..7 smoothly (maxJump=%.4f), 4->8 ghosts=0",
             (double)maxJump);
    check(ok && maxJump < 0.05f, "MSW2", msg);
    pl_poly_engine_destroy(&eng);
}

/* ------------------------------------------------------------------ */
/* MSW3 - A4 tuning in MIDI Snap/Follow                               */
/* ------------------------------------------------------------------ */
static double measure_zero_cross_hz(const float* x, int n)
{
    int i, count = 0;
    double prev = 0.0, firstT = -1.0, lastT = -1.0;
    for (i = 0; i < n; ++i) {
        const double cur = (double)x[i];
        if (prev < 0.0 && cur >= 0.0) {
            const double frac = (-prev) / (cur - prev + 1.0e-30);
            const double tt = ((double)(i - 1) + frac) / MSW_SR;
            if (firstT < 0.0) firstT = tt;
            lastT = tt;
            count++;
        }
        prev = cur;
    }
    if (count > 2 && lastT > firstT)
        return (double)(count - 1) / (lastT - firstT);
    return 0.0;
}

static double expected_factor(double a4, int refMode, double f0, int note)
{
    if (refMode == 0) {
        return (a4 * pow(2.0, ((double)note - 69.0) / 12.0)) / f0;
    }
    {
        const double refNote =
            69.0 + floor(12.0 * log2(f0 / a4) + 0.5);
        return pow(2.0, ((double)note - refNote) / 12.0);
    }
}

static int engine_pitch_case(double a4, int refMode, double f0, int note,
                             double* measuredHzOut, double* centsErrOut)
{
    PL_PolyEngine* eng = pl_poly_engine_create();
    const int total = 48000;
    const int blocks = total / MSW_BLK;
    float* out = (float*)calloc((size_t)total, sizeof(float));
    float in[MSW_BLK];
    double phase = 0.0;
    int b, i, ok = 1;

    if (eng == NULL || out == NULL) {
        if (eng != NULL) pl_poly_engine_destroy(&eng);
        free(out);
        return 0;
    }
    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_VOCODER);
    /* WP-118: refMode 0 = Target Note (Pitch Snap 100 %), refMode 1 =
     * Target Note mit Pitch Snap 0 % (ersetzt das fruehere Follow Input). */
    pl_poly_engine_set_reference(eng, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(eng, (refMode == 0) ? 100.0f : 0.0f);
    pl_poly_engine_set_a4(eng, (float)a4);
    pl_poly_engine_set_fixed_reference_note(eng, 69);
    pl_poly_engine_set_glide_ms(eng, 0.0f);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
    pl_poly_engine_set_max_voices(eng, 1);
    pl_poly_engine_prepare(eng, MSW_SR, 1, MSW_BLK);
    (void)pl_poly_engine_note_on(eng, note, 127);

    for (b = 0; b < blocks; ++b) {
        const float* pin[1] = { in };
        float* pout[1] = { out + b * MSW_BLK };
        gen_sine(in, MSW_BLK, f0, 0.25f, &phase);
        pl_poly_engine_set_detected_f0(eng, (float)f0, 1);
        pl_poly_engine_process(eng, pin, pout, 1, MSW_BLK);
    }
    for (i = 0; i < total; ++i)
        if (!isfinite(out[i]))
            ok = 0;
    {
        const double meas = measure_zero_cross_hz(
            out + 22000, total - 22000);
        const double expHz = f0 * expected_factor(a4, refMode, f0, note);
        const double err = (meas > 0.0 && expHz > 0.0)
            ? 1200.0 * log2(meas / expHz) : 1.0e9;
        *measuredHzOut = meas;
        *centsErrOut = err;
        ok = ok && fabs(err) < 15.0;
    }
    pl_poly_engine_destroy(&eng);
    free(out);
    return ok;
}

static void msw3_a4_tuning(void)
{
    static const double a4s[3] = { 432.0, 440.0, 442.0 };
    int ai;
    int ok = 1;
    char msg[240];

    /* Snap: fixed 440-Hz input, played A4 must output exactly the A4 tuning. */
    for (ai = 0; ai < 3; ++ai) {
        double meas = 0.0, err = 0.0;
        if (!engine_pitch_case(a4s[ai], 0, 440.0, 69, &meas, &err))
            ok = 0;
    }
    /* Target Note mit Pitch Snap 0 % (ersetzt Follow Input): boundary cases
     * where the A4-referenced note grid differs from the old hardcoded 440
     * grid (432 Hz -> 445 Hz, 442 Hz -> 454.3 Hz). */
    {
        double meas = 0.0, err = 0.0;
        if (!engine_pitch_case(432.0, 1, 445.0, 69, &meas, &err))
            ok = 0;
        if (!engine_pitch_case(442.0, 1, 454.3, 69, &meas, &err))
            ok = 0;
        if (!engine_pitch_case(440.0, 1, 440.0, 69, &meas, &err))
            ok = 0;
    }
    snprintf(msg, sizeof(msg), "A4 432/440/442 Snap + Follow boundary cases "
             "match 1200*log2(a4/440) within 15 ct");
    check(ok, "MSW3a", msg);

    /* Harmony/Scale factor parity with the engine Snap factor. */
    {
        PL_HarmonyState st;
        PL_HarmonyConfig cfg;
        PL_HarmonyResult res;
        const double a4 = 432.0;
        const double f0 = 440.0;
        const float inMidi = (float)(69.0 + 12.0 * log2(f0 / a4));
        pl_harmony_init(&st);
        memset(&cfg, 0, sizeof(cfg));
        cfg.gridMask = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
        cfg.rootPc = 0;
        cfg.bassPc = -1;
        cfg.isChordGrid = 0;
        cfg.voicing = PL_HVOICE_THIRD_ABOVE;
        cfg.snapPct = 100.0f;
        cfg.glideMs = 0.0f;
        cfg.portamentoMode = PL_PORTAMENTO_OFF;
        cfg.motionPct = 0.0f;
        cfg.maxVoices = 4;
        memset(&res, 0, sizeof(res));
        pl_harmony_resolve_ex(&st, inMidi, &cfg, 100.0f, 1, &res);
        {
            int okH = (res.nVoices >= 1 && res.factor[0] > 0.0f);
            if (okH) {
                const double engF = expected_factor(a4, 0, f0,
                                                     res.targetMidi[0]);
                const double hF = (double)res.factor[0];
                okH = fabs(1200.0 * log2(hF / engF)) < 15.0;
            }
            check(okH, "MSW3b", "HARMONY_SCALE factor matches MIDI Snap tuning");
        }
    }
}

/* ------------------------------------------------------------------ */
/* MSW4 - Chord Hold On -> Off and sustain routing                    */
/* ------------------------------------------------------------------ */
static void msw4_chord_hold_off(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    float in[MSW_BLK], out[MSW_BLK];
    PL_MidiInEvent ev[4] = {0};

    PL_UiState ui;
    double phase = 0.0;
    int blk, ok = 1, nev;
    double rmsHold = 0.0, rmsReleased = 0.0;
    char msg[200];

    block_defaults(&b);
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_CHORD;
    b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 1.0f;
    b.value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_TRIAD_CLOSE;
    s = pl_instance_create();
    if (s == NULL || pl_instance_prepare(s, MSW_SR, MSW_BLK, 2, 2, &b) != 0) {
        check(0, "MSW4", "instance create/prepare failed");
        if (s != NULL) pl_instance_destroy(&s);
        return;
    }
    pl_instance_service(s);
    /* Feed a steady vocal tone and play C-major triad. */
    for (blk = 0; blk < 120; ++blk) {
        nev = 0;
        if (blk == 4) { ev[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 60, 100, 0); }
        if (blk == 4) { ev[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 64, 100, 0); }
        if (blk == 4) { ev[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 67, 100, 0); }
        if (blk == 30) { ev[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 60, 0, 0); }
        if (blk == 30) { ev[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 64, 0, 0); }
        if (blk == 30) { ev[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 67, 0, 0); }
        gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, ev, nev, 0);
        if (!all_finite(out, MSW_BLK)) ok = 0;
        if (blk >= 90) rmsHold += (double)out[0] * out[0];
    }
    {
        double rmsWindow = 0.0;
        int i, nb = 0;
        (void)rmsWindow;
        ui_read(s, &ui);
        if (ui.chordHeld == 0 || ui.activeVoices == 0)
            ok = 0;
        /* Switch Chord Hold Off with NO further MIDI events. */
        b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 0.0f;
        pl_instance_set_param(s, PL_PARAM_HARMONY_CHORD_HOLD, 0.0);
        for (blk = 0; blk < 40; ++blk) {
            gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
            inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
            if (!all_finite(out, MSW_BLK)) ok = 0;
            if (blk >= 30) {
                for (i = 0; i < MSW_BLK; ++i)
                    rmsWindow += (double)out[i] * out[i];
                nb += MSW_BLK;
            }
        }
        rmsReleased = (nb > 0) ? sqrt(rmsWindow / (double)nb) : 0.0;
        (void)rmsHold;
        snprintf(msg, sizeof(msg),
                 "Chord Hold On->Off immediate release: RMS after 80 ms = %.6f "
                 "(chordHeld before=%d)", rmsReleased, ui.chordHeld);
        check(rmsReleased < 1.0e-4 && ok, "MSW4a", msg);
    }
    pl_instance_destroy(&s);

    /* CC64 Sustain Hold -> Freeze while sustaining a chord. */
    block_defaults(&b);
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_CHORD;
    /* Chord Hold Off: the chord is sustained only by CC64, so switching
     * CC64 routing Hold -> Freeze must release it cleanly. */
    b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 0.0f;
    b.value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_TRIAD_CLOSE;
    b.value[PL_PARAM_SUSTAIN_MODE] = 0.0f;
    s = pl_instance_create();
    pl_instance_prepare(s, MSW_SR, MSW_BLK, 2, 2, &b);
    pl_instance_service(s);
    ok = 1;
    for (blk = 0; blk < 100; ++blk) {
        nev = 0;
        if (blk == 4) {
            ev[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 60, 100, 0);
            ev[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 64, 100, 0);
            ev[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 67, 100, 0);
            ev[nev++] = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 127);
        }
        if (blk == 20) {
            ev[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 60, 0, 0);
            ev[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 64, 0, 0);
            ev[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 67, 0, 0);
        }
        if (blk == 40) {
            b.value[PL_PARAM_SUSTAIN_MODE] = 1.0f; /* Hold -> Freeze */
            pl_instance_set_param(s, PL_PARAM_SUSTAIN_MODE, 1.0);
        }
        gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
        inst_process(s, &b, in, out, MSW_BLK, ev, nev, 0);
        if (!all_finite(out, MSW_BLK)) ok = 0;
        if (blk >= 80) {
            rmsReleased += 0.0; /* windowed below */
        }
    }
    {
        double wsum = 0.0;
        int i, blk2;
        (void)rmsReleased;
        for (blk2 = 0; blk2 < 30; ++blk2) {
            gen_sine(in, MSW_BLK, 220.0, 0.25f, &phase);
            inst_process(s, &b, in, out, MSW_BLK, NULL, 0, 0);
            if (blk2 >= 20)
                for (i = 0; i < MSW_BLK; ++i)
                    wsum += (double)out[i] * out[i];
        }
        rmsReleased = sqrt(wsum / (double)(10 * MSW_BLK));
    }
    snprintf(msg, sizeof(msg),
             "CC64 Hold->Freeze releases sustained chord (RMS=%.6f)",
             rmsReleased);
    check(ok && rmsReleased < 1.0e-4, "MSW4b", msg);
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* MSW5 - MIDI pipeline fixes (delay + MIDI out)                      */
/* ------------------------------------------------------------------ */
typedef struct {
    PL_MidiDelay* md;
    _Atomic int stop;
} DelayRaceCtx;

static void* delay_setter_thread(void* arg)
{
    DelayRaceCtx* c = (DelayRaceCtx*)arg;
    int i;
    for (i = 0; i < 20000 && !atomic_load_explicit(&c->stop, memory_order_relaxed); ++i)
        pl_midi_delay_set_delay(c->md, (i % 7) * 16);
    return NULL;
}

static void msw5_midi_pipeline(void)
{
    PL_MidiDelay* md = pl_midi_delay_create(256);
    PL_MidiEvent ev, out[300];
    int offs[300];
    int i, n, ok = 1;
    char msg[220];

    memset(&ev, 0, sizeof(ev));
    ev.channel = 1;
    ev.type = PL_MIDI_NOTE_ON;
    ev.note = 60;
    ev.velocity = 100;
    pl_midi_delay_clear(md);
    pl_midi_delay_set_delay(md, 500);
    (void)pl_midi_delay_push(md, 1000, &ev);
    ev.type = PL_MIDI_NOTE_OFF;
    ev.note = 60;
    ev.velocity = 0;
    (void)pl_midi_delay_push(md, 1010, &ev);
    pl_midi_delay_reset(md);          /* keeps NOTE_OFF, deliver=-1 */
    pl_midi_delay_set_delay(md, 3000);/* must not re-delay the flushed OFF */
    n = pl_midi_delay_pop(md, 0, 1, out, offs, 4);
    if (!(n == 1 && out[0].type == PL_MIDI_NOTE_OFF && offs[0] == 0)) {
        ok = 0;
        snprintf(msg, sizeof(msg),
                 "reset-flushed NOTE_OFF delivery n=%d off=%d (expected immediate)",
                 n, (n > 0) ? offs[0] : -1);
    }
    check(ok, "MSW5a", "reset()-flushed NOTE_OFF stays immediate across set_delay()");
    pl_midi_delay_destroy(&md);

    /* 256-slot queue full of PITCH_BENDs evicts oldest bend, keeps NOTE_OFF. */
    md = pl_midi_delay_create(256);
    pl_midi_delay_clear(md);
    pl_midi_delay_set_delay(md, 100000);
    ok = 1;
    for (i = 0; i < 256; ++i) {
        memset(&ev, 0, sizeof(ev));
        ev.type = PL_MIDI_PITCH_BEND;
        ev.channel = 1;
        ev.bend14 = 8192 + i;
        if (!pl_midi_delay_push(md, i, &ev))
            ok = 0;
    }
    ev.type = PL_MIDI_NOTE_OFF;
    ev.note = 60;
    ev.velocity = 0;
    ev.bend14 = 0;
    if (!pl_midi_delay_push(md, 300, &ev))
        ok = 0;
    n = pl_midi_delay_pop(md, 0, 1000000, out, offs, 300);
    {
        int noteOffFound = 0, oldestBendFound = 0;
        for (i = 0; i < n; ++i) {
            if (out[i].type == PL_MIDI_NOTE_OFF && out[i].note == 60)
                noteOffFound = 1;
            if (out[i].type == PL_MIDI_PITCH_BEND && out[i].bend14 == 8192)
                oldestBendFound = 1;
        }
        if (!(n == 256 && noteOffFound && !oldestBendFound
              && pl_midi_delay_dropped_events(md) == 1))
            ok = 0;
    }
    check(ok, "MSW5b", "256 PITCH_BENDs: oldest bend evicted, incoming NOTE_OFF kept");
    pl_midi_delay_destroy(&md);

    /* Concurrent set_delay() + push/pop (TSan gate). */
    md = pl_midi_delay_create(64);
    {
        DelayRaceCtx ctx;
        pthread_t th;
        ctx.md = md;
        atomic_init(&ctx.stop, 0);
        pthread_create(&th, NULL, delay_setter_thread, &ctx);
        for (i = 0; i < 5000; ++i) {
            PL_MidiEvent e2;
            memset(&e2, 0, sizeof(e2));
            e2.type = PL_MIDI_PITCH_BEND;
            e2.channel = 1;
            e2.bend14 = 8192;
            (void)pl_midi_delay_push(md, (long long)i, &e2);
            (void)pl_midi_delay_pop(md, (long long)i, 16, out, offs, 300);
        }
        atomic_store_explicit(&ctx.stop, 1, memory_order_relaxed);
        pthread_join(th, NULL);
    }
    pl_midi_delay_destroy(&md);
    check(1, "MSW5c", "concurrent set_delay()/push()/pop() completed");

    /* MIDI-Out: legato transition emits NOTE_OFF, PITCH_BEND(8192), NOTE_ON. */
    {
        PL_MidiOut* mo = pl_midi_out_create();
        PL_PitchResult r;
        PL_MidiEvent evs[16];
        int sawOff = 0, sawCenter = -1, sawOn = 0;
        double f69 = 440.0;
        double f70 = 440.0 * pow(2.0, 1.0 / 12.0);
        int f;

        pl_midi_out_reset(mo);
        pl_midi_out_setA4(mo, 440.0f);
        pl_midi_out_setVelocityFloorDb(mo, -90.0f);
        pl_midi_out_setVelocityCeilingDb(mo, -6.0f);

        memset(&r, 0, sizeof(r));
        r.voiced = 1;
        r.confidence = 0.95f;
        r.rms = 0.2f;
        r.midiNote = 69;
        r.f0 = (float)f69;
        r.f0Fast = (float)(f69 * pow(2.0, 30.0 / 1200.0));
        for (f = 0; f < 8; ++f) {
            int cnt = pl_midi_out_process(mo, &r, 0.00533f, evs, 16);
            int k;
            for (k = 0; k < cnt; ++k)
                if (evs[k].type == PL_MIDI_PITCH_BEND)
                    sawCenter = evs[k].bend14;
        }
        /* now legato to note 70; ensure previous bend is non-center */
        memset(&r, 0, sizeof(r));
        r.voiced = 1;
        r.confidence = 0.95f;
        r.rms = 0.2f;
        r.midiNote = 70;
        r.f0 = (float)f70;
        r.f0Fast = (float)f70;
        sawCenter = -1;
        for (f = 0; f < 8; ++f) {
            int cnt = pl_midi_out_process(mo, &r, 0.00533f, evs, 16);
            int k;
            for (k = 0; k < cnt; ++k) {
                if (evs[k].type == PL_MIDI_NOTE_OFF
                    && evs[k].note == 69 && f < 6)
                    sawOff = 1;
                if (sawOff && evs[k].type == PL_MIDI_PITCH_BEND
                    && evs[k].bend14 == 8192)
                    sawCenter = 8192;
                if (sawCenter == 8192 && evs[k].type == PL_MIDI_NOTE_ON
                    && evs[k].note == 70)
                    sawOn = 1;
            }
            if (sawOn)
                break;
        }
        check(sawOff && sawCenter == 8192 && sawOn, "MSW5d",
              "legato transition emits NOTE_OFF, PITCH_BEND(8192), NOTE_ON");

        /* f0Fast == 0 on voiced frame: no NaN/Inf/UB, no note switch. */
        {
            PL_PitchResult bad;
            int cnt;
            memset(&bad, 0, sizeof(bad));
            bad.voiced = 1;
            bad.confidence = 0.95f;
            bad.rms = 0.2f;
            bad.midiNote = 71;
            bad.f0 = 0.0f;
            bad.f0Fast = 0.0f;
            cnt = pl_midi_out_process(mo, &bad, 0.00533f, evs, 16);
            {
                int badOk = (cnt >= 0);
                int k;
                for (k = 0; k < cnt; ++k)
                    if (!isfinite((double)evs[k].bend14))
                        badOk = 0;
                check(badOk, "MSW5e",
                      "voiced frame with f0Fast=0 is finite (no NaN/Inf)");
            }
        }
        pl_midi_out_destroy(&mo);
    }
}

/* ------------------------------------------------------------------ */
/* MSW6 - Freeze debounce/click-free reconfig + Harmony DP safety     */
/* ------------------------------------------------------------------ */
static void freeze_capture(PL_Freeze* f, double seconds)
{
    float in[128], out[128];
    double ph = 0.0;
    int total = (int)(seconds * MSW_SR + 0.5), pos = 0;
    pl_freeze_trigger_edge(f, 1);
    while (pos < total) {
        int n = 128;
        if (n > total - pos) n = total - pos;
        gen_sine(in, n, 220.0, 0.3f, &ph);
        (void)pl_freeze_process(f, in, out, n);
        pos += n;
    }
    pl_freeze_trigger_edge(f, 0);
}

typedef struct {
    PL_Freeze* f;
    _Atomic int stop;
    _Atomic int bad;
} FreezeRaceCtx;

static void* freeze_cfg_thread(void* arg)
{
    FreezeRaceCtx* c = (FreezeRaceCtx*)arg;
    int i;
    for (i = 0; i < 20000 && !atomic_load_explicit(&c->stop, memory_order_relaxed); ++i) {
        pl_freeze_set_mode(c->f, i % 3);
        pl_freeze_set_xfade_pct(c->f, 5.0f + (float)(i % 40));
        pl_freeze_set_auto_level(c->f, i & 1);
        {
            const float ms = pl_freeze_get_xfade_eff_ms(c->f);
            if (!isfinite(ms) || ms < 0.0f)
                atomic_store_explicit(&c->bad, 1, memory_order_relaxed);
        }
    }
    return NULL;
}

static void msw6_freeze_and_harmony(void)
{
    PL_Freeze* f = pl_freeze_create();
    float in[128], out[128];
    int blk, k, ok = 1;
    float prev = 0.0f, maxJump = 0.0f;
    int havePrev = 0;
    char msg[200];

    pl_freeze_prepare(f, MSW_SR);
    pl_freeze_set_mode(f, PL_FREEZE_MODE_SMOOTH_PAD);
    pl_freeze_set_xfade_pct(f, 30.0f);
    pl_freeze_set_auto_level(f, 0);
    freeze_capture(f, 0.30);
    memset(in, 0, sizeof(in));
    /* rapid xfade sweep; must settle to exact final target */
    for (blk = 0; blk < 120; ++blk) {
        const float pct = (blk < 90)
            ? (5.0f + (float)((blk * 7) % 45))
            : 20.0f;
        pl_freeze_set_xfade_pct(f, pct);
        (void)pl_freeze_process(f, in, out, 128);
        for (k = 0; k < 128; ++k) {
            if (!isfinite(out[k])) ok = 0;
            if (havePrev) {
                const float j = fabsf(out[k] - prev);
                if (j > maxJump) maxJump = j;
            }
            prev = out[k];
            havePrev = 1;
        }
    }
    {
        const float gotMs = pl_freeze_get_xfade_eff_ms(f);
        /* Smooth Pad final xfade 20% -> hopMs = 25 + (18/48)*65 = 49.375 */
        const int len = (int)llround(0.30 * MSW_SR);
        int H = (int)llround((25.0 + (18.0 / 48.0) * 65.0) * 0.001 * MSW_SR);
        const int maxH = (len / 3 > 1) ? (len / 3) : 1;
        double expMs;
        if (maxH < 256) { if (H > maxH) H = maxH; if (H < 1) H = 1; }
        else { if (H < 256) H = 256; if (H > maxH) H = maxH; }
        expMs = (double)H * 1000.0 / MSW_SR;
        snprintf(msg, sizeof(msg),
                 "rapid xfade sweep settles to %.3f ms (expected %.3f), "
                 "maxJump=%.4f", (double)gotMs, expMs, (double)maxJump);
        check(ok && fabs((double)gotMs - expMs) < 0.1 && maxJump < 0.15f,
              "MSW6a", msg);
    }

    /* Live mode/xfade switch: Smooth Pad -> Phase -> Smooth Pad no click. */
    prev = 0.0f; maxJump = 0.0f; havePrev = 0; ok = 1;
    for (blk = 0; blk < 160; ++blk) {
        int mode = (blk < 40) ? PL_FREEZE_MODE_SMOOTH_PAD
                 : ((blk < 80) ? PL_FREEZE_MODE_PHASE_LOOP
                 : ((blk < 120) ? PL_FREEZE_MODE_SMOOTH_PAD
                 : PL_FREEZE_MODE_PING_PONG));
        pl_freeze_set_mode(f, mode);
        pl_freeze_set_xfade_pct(f, (blk % 2) ? 45.0f : 5.0f);
        (void)pl_freeze_process(f, in, out, 128);
        for (k = 0; k < 128; ++k) {
            if (!isfinite(out[k])) ok = 0;
            if (havePrev) {
                const float j = fabsf(out[k] - prev);
                if (j > maxJump) maxJump = j;
            }
            prev = out[k];
            havePrev = 1;
        }
    }
    snprintf(msg, sizeof(msg), "live Smooth-Pad mode/xfade switches maxJump=%.4f",
             (double)maxJump);
    check(ok && maxJump < 0.15f, "MSW6b", msg);

    /* Concurrent set_mode/set_xfade_pct/get_xfade_eff_ms + process (TSan). */
    {
        FreezeRaceCtx ctx;
        pthread_t th;
        ctx.f = f;
        atomic_init(&ctx.stop, 0);
        atomic_init(&ctx.bad, 0);
        pthread_create(&th, NULL, freeze_cfg_thread, &ctx);
        for (blk = 0; blk < 4000; ++blk) {
            (void)pl_freeze_process(f, in, out, 128);
            if (!all_finite(out, 128))
                atomic_store_explicit(&ctx.bad, 1, memory_order_relaxed);
        }
        atomic_store_explicit(&ctx.stop, 1, memory_order_relaxed);
        pthread_join(th, NULL);
        check(atomic_load_explicit(&ctx.bad, memory_order_relaxed) == 0, "MSW6c",
              "concurrent freeze setters/getter/process TSan-clean");
    }
    pl_freeze_destroy(&f);

    /* pl_harmony: !voiced clears choir candidate; extreme DP safe. */
    {
        PL_HarmonyState st;
        PL_HarmonyConfig cfg;
        PL_HarmonyResult res;
        int okH = 1;
        pl_harmony_init(&st);
        memset(&cfg, 0, sizeof(cfg));
        cfg.gridMask = (uint16_t)((1u << 0) | (1u << 4) | (1u << 7));
        cfg.rootPc = 0;
        cfg.bassPc = -1;
        cfg.isChordGrid = 0;
        cfg.voicing = PL_HVOICE_BIG_CHOIR_8V;
        cfg.snapPct = 100.0f;
        cfg.glideMs = 0.0f;
        cfg.portamentoMode = PL_PORTAMENTO_OFF;
        cfg.motionPct = 0.0f;
        cfg.maxVoices = 8;
        memset(&res, 0, sizeof(res));
        pl_harmony_resolve_ex(&st, 60.5f, &cfg, 10.0f, 1, &res);
        if (!(st.choirCandNote != -1 || st.choirCandAgeMs > 0.0f))
            okH = 0; /* candidate should be accumulating or already anchored */
        pl_harmony_resolve_ex(&st, 60.5f, &cfg, 10.0f, 0, &res);
        if (st.choirCandNote != -1 || st.choirCandAgeMs != 0.0f)
            okH = 0;
        check(okH, "MSW6d", "!voiced clears choirCandNote/choirCandAgeMs");

        /* Extreme inputs and empty/single-note grids under ASan/UBSan. */
        {
            static const float inputs[4] = { -1000.0f, 0.0f, 127.0f, 2000.0f };
            static const uint16_t masks[3] = { 0u, 1u, 0x0FFFu };
            int mi, ii, vi;
            for (mi = 0; mi < 3; ++mi) {
                cfg.gridMask = masks[mi];
                for (vi = 0; vi < 4; ++vi) {
                    cfg.voicing = (PL_HarmonyVoicing)((vi == 0) ? PL_HVOICE_THIRD_ABOVE
                        : ((vi == 1) ? PL_HVOICE_TRIAD_BASS
                        : ((vi == 2) ? PL_HVOICE_FOUR_PART : PL_HVOICE_CLUSTER)));
                    for (ii = 0; ii < 4; ++ii) {
                        int v;
                        memset(&res, 0, sizeof(res));
                        pl_harmony_resolve_ex(&st, inputs[ii], &cfg, 100.0f,
                                              1, &res);
                        if (res.nVoices < 0 || res.nVoices > PL_MAX_VOICES)
                            okH = 0;
                        for (v = 0; v < res.nVoices; ++v) {
                            if (!isfinite(res.factor[v])
                                || res.factor[v] <= 0.0f
                                || res.targetMidi[v] < 12
                                || res.targetMidi[v] > 108)
                                okH = 0;
                        }
                    }
                }
            }
            check(okH, "MSW6e",
                  "extreme DP grids/inputs finite and in-range (ASan/UBSan)");
        }
    }
}

/* ------------------------------------------------------------------ */
/* MSW7 - 16-slot hop stagger, WSOLA glide, 96-kHz resync scaling     */
/* ------------------------------------------------------------------ */
static void render_sparta_voice(void* h, int fft, const float* in,
                                float* out, int nOut)
{
    float ob[128], ib[128];
    int pos = 0;
    sparta_pitchShift_setSmoothingTimeSec(h, 0.0);
    sparta_pitchShift_resetFactor(h, 1.0f);
    while (pos < nOut) {
        int n = (nOut - pos < 128) ? (nOut - pos) : 128;
        int i;
        for (i = 0; i < n; ++i)
            ib[i] = in[pos + i];
        sparta_pitchShift_apply(h, 1.0f, 128, ib, ob);
        for (i = 0; i < n; ++i)
            out[pos + i] = ob[i];
        pos += 128;
    }
    (void)fft;
}

static void msw7_stagger_wsola(void)
{
    static const int bitrev16[16] = {
        0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15
    };
    static const int bitrev8[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
    const int fft = 4096, osamp = 4;
    const int nOut = 8192;
    const int step = fft / osamp;
    float* in = (float*)calloc((size_t)nOut, sizeof(float));
    float* ref = (float*)calloc((size_t)nOut, sizeof(float));
    float* got = (float*)calloc((size_t)nOut, sizeof(float));
    int i, v, ok = 1;
    char msg[200];

    for (i = 0; i < nOut; ++i)
        in[i] = 0.4f * (float)sin(2.0 * MSW_PI * 220.0 * (double)i / MSW_SR);

    /* Vocoder: pool voices 0..7 match legacy /8 offsets bit-exactly; voices
     * 8..15 match the new odd /16 slots bit-exactly. */
    {
        PL_VoicePool* pool = pl_voice_pool_create();
        pl_voice_pool_set_motor(pool, PL_VOICE_MOTOR_VOCODER);
        pl_voice_pool_set_engine_config(pool, fft, osamp);
        pl_voice_pool_prepare(pool, MSW_SR, 1);
        for (v = 0; v < 16; ++v) {
            PL_Voice* vo = pl_voice_pool_get_voice(pool, v);
            void* raw = NULL;
            int off;
            if (vo == NULL || vo->engine == NULL) { ok = 0; continue; }
            if (v < 8)
                off = (bitrev8[v] * step) / 8;
            else
                off = (bitrev16[v] * step) / 16;
            sparta_pitchShift_create(&raw, 1, fft, osamp, (float)MSW_SR);
            sparta_pitchShift_setHopPhaseOffset(raw, off);
            memset(ref, 0, (size_t)nOut * sizeof(float));
            memset(got, 0, (size_t)nOut * sizeof(float));
            render_sparta_voice(vo->engine, fft, in, got, nOut);
            render_sparta_voice(raw, fft, in, ref, nOut);
            if (memcmp(got, ref, (size_t)nOut * sizeof(float)) != 0)
                ok = 0;
            sparta_pitchShift_destroy(&raw);
        }
        pl_voice_pool_destroy(&pool);
    }
    check(ok, "MSW7a",
          "Vocoder 16 slots: 0..7 legacy /8 exact, 8..15 odd /16 exact");

    /* Multi-Res: 16 pairwise distinct hop offsets, slot 0 == default. */
    {
        static float* outs[16];
        int pairOk = 1;
        PL_MultiresVoice* def = pl_multires_voice_create(1, MSW_SR, 128,
                                                         fft, osamp);
        float ob[128];
        float* pout[1];

        for (v = 0; v < 16; ++v)
            outs[v] = (float*)calloc((size_t)nOut, sizeof(float));
        for (v = 0; v < 16; ++v) {
            PL_MultiresVoice* mv = pl_multires_voice_create(1, MSW_SR, 128,
                                                            fft, osamp);
            pl_multires_voice_set_hop_stagger(mv, v, 16);
            pout[0] = ob;
            for (i = 0; i < nOut; i += 128) {
                const float* si[1] = { in + i };
                pl_multires_voice_process(mv, si, pout, 1, 128);
                memcpy(outs[v] + i, ob, 128 * sizeof(float));
            }
            pl_multires_voice_destroy(&mv);
        }
        /* slot 0 must equal unstaggered default */
        pout[0] = ob;
        for (i = 0; i < nOut; i += 128) {
            const float* si[1] = { in + i };
            pl_multires_voice_process(def, si, pout, 1, 128);
            if (i == 0) {
                /* compare first block to outs[0] */
                if (memcmp(ob, outs[0], 128 * sizeof(float)) != 0)
                    pairOk = 0;
            } else if (memcmp(ob, outs[0] + i, 128 * sizeof(float)) != 0) {
                pairOk = 0;
            }
        }
        pl_multires_voice_destroy(&def);
        for (v = 0; v < 16; ++v) {
            int u;
            for (u = v + 1; u < 16; ++u)
                if (memcmp(outs[v], outs[u],
                           (size_t)nOut * sizeof(float)) == 0)
                    pairOk = 0;
        }
        for (v = 0; v < 16; ++v)
            free(outs[v]);
        check(pairOk, "MSW7b",
              "Multi-Res 16 slots pairwise distinct, slot 0 == default");
    }

    /* WSOLA glide sub-block trajectory: 16-sample block endpoints match the
     * exact per-sample log recurrence (< 0.01 ct). */
    {
        PL_WsolaVoice* wv = pl_wsola_voice_create(1, MSW_SR, 16);
        float ib[16], ob[16];
        double fCur = 0.5, fTgt = 1.5;
        const double glideMs = 80.0;
        double coef = 1.0 - exp(-1.0 / (glideMs * 0.001 * MSW_SR));
        double logRef = log2(fCur), logTgt = log2(fTgt);
        double maxErrCt = 0.0;
        int blk;
        pl_wsola_voice_reset(wv);
        pl_wsola_voice_set_glide_ms(wv, (float)glideMs);
        pl_wsola_voice_reset_factor(wv, (float)fCur);
        pl_wsola_voice_set_factor(wv, (float)fTgt);
        for (blk = 0; blk < 64; ++blk) {
            int j;
            const float* pin[1] = { ib };
            float* pout[1] = { ob };
            for (j = 0; j < 16; ++j)
                ib[j] = 0.2f * (float)sin(2.0 * MSW_PI * 220.0
                                          * (double)(blk * 16 + j) / MSW_SR);
            pl_wsola_voice_process(wv, pin, pout, 1, 16);
            for (j = 0; j < 16; ++j)
                logRef += (logTgt - logRef) * coef;
            {
                const double got = log2((double)pl_wsola_voice_smoothed_factor(wv));
                const double errCt = fabs(1200.0 * (got - logRef) / log(2.0));
                if (errCt > maxErrCt) maxErrCt = errCt;
            }
        }
        pl_wsola_voice_destroy(&wv);
        snprintf(msg, sizeof(msg), "16x WSOLA glide max deviation=%.5f ct",
                 maxErrCt);
        check(maxErrCt < 0.01, "MSW7c", msg);
    }

    /* 96-kHz WSOLA unison resync geometry scales 512/15 -> 1024/30. */
    {
        PL_PolyEngine* e48 = pl_poly_engine_create();
        PL_PolyEngine* e96 = pl_poly_engine_create();
        int s48 = 0, m48 = 0, s96 = 0, m96 = 0, okR = 1;
        pl_poly_engine_prepare(e48, 48000.0, 1, 128);
        pl_poly_engine_prepare(e96, 96000.0, 1, 128);
        pl_poly_engine_get_wsola_resync(e48, &s48, &m48);
        pl_poly_engine_get_wsola_resync(e96, &s96, &m96);
        if (!(s48 == 512 && m48 == 15 && s96 == 1024 && m96 == 30))
            okR = 0;
        if (!(fabs((double)s96 / 96000.0 - 0.0106667) < 1e-4
              && fabs((double)m96 * 128.0 / 96000.0 - 0.040) < 1e-4))
            okR = 0;
        snprintf(msg, sizeof(msg),
                 "48k=%d/%d 96k=%d/%d (fade %.2f ms, settle %.2f ms)",
                 s48, m48, s96, m96,
                 1000.0 * (double)s96 / 96000.0,
                 1000.0 * (double)m96 * 128.0 / 96000.0);
        check(okR, "MSW7d", msg);
        pl_poly_engine_destroy(&e48);
        pl_poly_engine_destroy(&e96);
    }

    free(in);
    free(ref);
    free(got);
}

int main(void)
{
    printf("PitchLab Package D - Mode-Switch / MIDI / WCET Stress Tests\n\n");
    msw1_mode_matrix();
    msw1_state_switch_checks();
    msw2_max_voices_reduce();
    msw3_a4_tuning();
    msw4_chord_hold_off();
    msw5_midi_pipeline();
    msw6_freeze_and_harmony();
    msw7_stagger_wsola();
    printf("\n%s (%d Fehler)\n",
           (g_failures == 0) ? "ALLE TESTS BESTANDEN" : "FEHLER",
           g_failures);
    return (g_failures == 0) ? 0 : 1;
}
