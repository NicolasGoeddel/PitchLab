/*
 * PitchLab - Smoke test for split pl_instance modules (WP-121 Stage 4).
 *
 * Exercises parameter-apply/request round-trip (pl_instance_params.c),
 * Scale vs. MIDI Chord harmony chunk dispatch (pl_instance_process.c), and
 * JSON-v2 state save/load round-trip (pl_instance_state.c).
 */

#include "pl_instance.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_fails = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__);                              \
            g_fails++;                                                                             \
        }                                                                                          \
    } while (0)

static void fill_block(PL_Instance* inst, PL_ParamBlock* blk)
{
    int i;
    (void)inst;
    memset(blk, 0, sizeof(*blk));
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        blk->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
}

int main(void)
{
    PL_Instance* inst = pl_instance_create();
    PL_Instance* inst2 = pl_instance_create();
    PL_ParamBlock blk;
    float inBuf[128], outL[128], outR[128];
    const float* inPtrs[2] = {inBuf, inBuf};
    float* outPtrs[2] = {outL, outR};
    unsigned char stateBuf[16384];
    size_t stateLen;
    PL_StateResult sr;
    PL_MidiInEvent ev[3] = {0};

    PL_MidiOutEvent outEv[16];
    int nOutEv = 0;
    int b, i;

    CHECK(inst != NULL && inst2 != NULL, "instance create");
    if (inst == NULL || inst2 == NULL) return 1;

    fill_block(inst, &blk);
    CHECK(pl_instance_prepare(inst, 48000.0, 128, 2, 2, &blk) == 0, "prepare");
    CHECK(pl_instance_prepare(inst2, 48000.0, 128, 2, 2, &blk) == 0, "prepare2");

    /* 1. Parameter apply & request round-trip */
    pl_instance_set_param(inst, PL_PARAM_PITCH_SEMITONES, 3.0);
    pl_instance_set_param(inst, PL_PARAM_DRY_WET, 65.0);
    pl_instance_request_max_voices(inst, 6);
    pl_instance_service(inst);
    CHECK(pl_instance_active_max_voices(inst) == 6, "max_voices applied");

    /* 2. Scale harmony chunk dispatch */
    blk.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_SCALE;
    blk.value[PL_PARAM_PITCH_SEMITONES] = 0.0f;
    blk.value[PL_PARAM_DRY_WET] = 100.0f;
    blk.value[PL_PARAM_MAX_VOICES] = 6.0f;
    pl_instance_begin_block(inst, &blk);
    for (b = 0; b < 8; ++b) {
        for (i = 0; i < 128; ++i) {
            const double t = (double)(b * 128 + i) / 48000.0;
            inBuf[i] = 0.25f * (float)sin(2.0 * 3.14159265358979323846 * 220.0 * t);
        }
        pl_instance_process(inst, inPtrs, outPtrs, 2, 2, 128, NULL, 0, outEv, 16, &nOutEv);
        for (i = 0; i < 128; ++i)
            CHECK(isfinite(outL[i]) && isfinite(outR[i]), "scale output finite");
    }

    /* 3. MIDI Chord harmony chunk dispatch */
    blk.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_CHORD;
    memset(ev, 0, sizeof(ev));
    ev[0].type = PL_MIDIIN_NOTE_ON;
    ev[0].note = 60;
    ev[0].velocity = 100;
    ev[1].type = PL_MIDIIN_NOTE_ON;
    ev[1].note = 64;
    ev[1].velocity = 100;
    ev[2].type = PL_MIDIIN_NOTE_ON;
    ev[2].note = 67;
    ev[2].velocity = 100;
    pl_instance_begin_block(inst, &blk);
    for (b = 0; b < 8; ++b) {
        pl_instance_process(inst, inPtrs, outPtrs, 2, 2, 128, (b == 0) ? ev : NULL,
                            (b == 0) ? 3 : 0, outEv, 16, &nOutEv);
        for (i = 0; i < 128; ++i)
            CHECK(isfinite(outL[i]) && isfinite(outR[i]), "chord output finite");
    }

    /* 4. JSON-v2 state save/load round-trip */
    pl_instance_set_param(inst, PL_PARAM_PITCH_SEMITONES, -5.0);
    pl_instance_set_param(inst, PL_PARAM_DRY_WET, 42.0);
    stateLen = pl_instance_state_save(inst, stateBuf, sizeof(stateBuf));
    CHECK(stateLen > 0 && stateLen < sizeof(stateBuf), "state save ok");
    sr = pl_instance_state_load(inst2, stateBuf, stateLen);
    CHECK(sr == PL_STATE_OK, "state load ok");
    {
        PL_InstanceState st;
        CHECK(pl_instance_state_get(inst2, &st) == 0, "state get ok");
        CHECK(fabsf(st.param[PL_PARAM_PITCH_SEMITONES] - (-5.0f)) < 1e-4f,
              "pitch semitones restored");
        CHECK(fabsf(st.param[PL_PARAM_DRY_WET] - 42.0f) < 1e-4f, "dry/wet restored");
    }

    pl_instance_destroy(&inst);
    pl_instance_destroy(&inst2);
    if (g_fails > 0) {
        fprintf(stderr, "instance_modules_test: %d failure(s)\n", g_fails);
        return 1;
    }
    printf("instance_modules_test: ALL PASS\n");
    return 0;
}
