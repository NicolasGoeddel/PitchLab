/*
 * PitchLab - Unit tests for PL_EngineParams (WP-121 Stage 2).
 *
 * Verifies canonical defaults, atomic mirror round-trip for every field,
 * build-config equality detection on every field, and bit-identical audio
 * parity between bulk apply and individual pl_poly_engine_set_* calls.
 */

#include "pl_engine_params.h"
#include "pl_lpc.h"
#include "pl_multires.h"
#include "pl_poly_engine.h"
#include "sparta_pitch_shift.h"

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

static void test_defaults(void)
{
    PL_EngineLiveParams live;
    PL_EngineBuildConfig cfg;

    pl_engine_live_defaults(&live);
    CHECK(live.maxVoices == 4, "default maxVoices");
    CHECK(live.mixMode == PL_MIX_SUM_1_OVER_N, "default mixMode");
    CHECK(live.dryWet == 1.0f, "default dryWet");
    CHECK(live.spread == 0.35f, "default spread");
    CHECK(live.refMode == PL_POLY_REF_SNAP_TO_NOTE, "default refMode");
    CHECK(live.pitchSnapPct == 100.0f, "default pitchSnapPct");
    CHECK(live.pitchPullSec == 0.0f, "default pitchPullSec");
    CHECK(live.a4 == 440.0f, "default a4");
    CHECK(live.fixedReferenceNote == 69, "default fixedReferenceNote");
    CHECK(live.glideMs == 80.0f, "default glideMs");
    CHECK(live.portamentoMode == PL_PORTAMENTO_OFF, "default portamentoMode");
    CHECK(live.phaseLock == SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT, "default phaseLock");
    CHECK(live.formantMode == SPARTA_PITCH_SHIFT_FORMANT_DEFAULT, "default formantMode");
    CHECK(live.formantShift == 1.0, "default formantShift");
    CHECK(live.formantMix == 1.0, "default formantMix");
    CHECK(live.lpcOrder == PL_LPC_ORDER, "default lpcOrder");
    CHECK(live.envSustainPct == 100.0f, "default envSustainPct");
    CHECK(live.envReleaseMs == 20.0f, "default envReleaseMs");
    CHECK(live.unisonMode == PL_UNISON_OFF, "default unisonMode");

    pl_engine_build_defaults(&cfg);
    CHECK(cfg.fftSize == PL_POLY_FFT_SIZE, "default fftSize");
    CHECK(cfg.osamp == PL_POLY_OSAMP, "default osamp");
    CHECK(cfg.motor == PL_VOICE_MOTOR_VOCODER, "default motor");
    CHECK(cfg.psyncWindowMs == 40, "default psyncWindowMs");
    CHECK(cfg.multiResShortFft == PL_MULTIRES_SHORT_AUTO, "default multiResShortFft");
    CHECK(cfg.beatboxBypass == 0, "default beatboxBypass");
    CHECK(cfg.formantLookahead == 0, "default formantLookahead");
    CHECK(cfg.detectorSyncMode == PL_POLY_SYNC_OFF, "default detectorSyncMode");
    CHECK(cfg.syncActiveForMode == 1, "default syncActiveForMode");
}

static void test_atomic_roundtrip(void)
{
    PL_EngineLiveParams src, dst;
    PL_EngineLiveAtomic atom;
    int v;

    memset(&src, 0, sizeof(src));
    src.maxVoices = 11;
    src.mixMode = PL_MIX_AUTO_AGC;
    src.dryWet = 0.625f;
    src.spread = 0.75f;
    src.refMode = PL_POLY_REF_FIXED_A4;
    src.pitchSnapPct = 42.5f;
    src.pitchPullSec = 1.25f;
    src.a4 = 432.0f;
    src.fixedReferenceNote = 60;
    src.glideMs = 35.0f;
    src.choirBassDb = -3.5f;
    src.choirAirDb = 2.25f;
    src.wetAttackSwellMs = 18.0f;
    src.detectorDriven = 1;
    src.portamentoMode = PL_PORTAMENTO_ALWAYS;
    src.phaseLock = 2;
    src.formantMode = 1;
    src.formantModel = 0;
    src.formantShift = 0.75;
    src.formantMix = 0.5;
    src.humAmount = 0.4f;
    src.humTimingMs = 15.0f;
    src.humDetuneCents = 14.0f;
    src.humScoop = 0.2f;
    src.humDynamics = 0.6f;
    src.humFormantSpreadPct = 25.0f;
    src.humRetriggerMs = 30.0f;
    src.humVoiceCharPct = 55.0f;
    src.lpcOrder = 24;
    src.pitchOffsetSemis = 3.0f;
    src.velocityDepth = 0.8f;
    src.modDepthCents = 75.0f;
    src.aftertouchMode = 1;
    src.modWheel = 0.3f;
    src.channelPressure = 0.45f;
    src.envAttackMs = 12.0f;
    src.envDecayMs = 40.0f;
    src.envSustainPct = 65.0f;
    src.envReleaseMs = 90.0f;
    src.harmonyEnvEnabled = 1;
    src.gateOverride = PL_POLY_GATE_FORCE_OPEN;
    src.voiceCeiling = 6;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        src.ovrValid[v] = (v & 1);
        src.ovrFactor[v] = 1.0f + 0.05f * (float)v;
        src.harmonyPan[v] = -0.8f + 0.1f * (float)v;
    }
    src.harmonyPanActive = 1;
    src.unisonMode = 2;
    src.unisonMonoMode = 1;
    src.multiResSplitHz = 1800.0f;

    pl_engine_live_atomic_init(&atom, &src);
    memset(&dst, 0xA5, sizeof(dst));
    pl_engine_live_atomic_load(&atom, &dst);
    CHECK(memcmp(&src, &dst, sizeof(src)) == 0, "atomic mirror exact roundtrip");
}

static void test_build_equal(void)
{
    PL_EngineBuildConfig a, b;

    pl_engine_build_defaults(&a);
    b = a;
    CHECK(pl_engine_build_equal(&a, &b) == 1, "equal defaults");

#define CHECK_DIFF(field, val)                                                                     \
    do {                                                                                           \
        b = a;                                                                                     \
        b.field = (val);                                                                           \
        CHECK(pl_engine_build_equal(&a, &b) == 0, "diff " #field);                                 \
    } while (0)

    CHECK_DIFF(fftSize, 2048);
    CHECK_DIFF(osamp, 8);
    CHECK_DIFF(motor, PL_VOICE_MOTOR_WSOLA);
    CHECK_DIFF(psyncWindowMs, 60);
    CHECK_DIFF(multiResShortFft, 2);
    CHECK_DIFF(beatboxBypass, 1);
    CHECK_DIFF(formantLookahead, 1);
    CHECK_DIFF(detectorSyncMs, 20.0f);
    CHECK_DIFF(detectorSyncMode, PL_POLY_SYNC_MANUAL);
    CHECK_DIFF(detectorSyncAutoMs, 15.0f);
    CHECK_DIFF(syncActiveForMode, 0);
#undef CHECK_DIFF
}

static void test_bulk_vs_individual_parity(void)
{
    PL_EngineBuildConfig cfg;
    PL_EngineLiveParams live;
    PL_HumanizeParams hp;
    PL_PolyEngine* eBulk = pl_poly_engine_create();
    PL_PolyEngine* eInd = pl_poly_engine_create();
    float inBuf[256], outBulkL[256], outBulkR[256], outIndL[256], outIndR[256];
    const float* inPtrs[2];
    float* outBulkPtrs[2];
    float* outIndPtrs[2];
    int b, i, v;

    CHECK(eBulk != NULL && eInd != NULL, "engine creation");
    if (eBulk == NULL || eInd == NULL) return;

    pl_engine_build_defaults(&cfg);
    cfg.fftSize = 2048;
    cfg.osamp = 4;
    cfg.motor = PL_VOICE_MOTOR_WSOLA;

    pl_engine_live_defaults(&live);
    live.maxVoices = 6;
    live.dryWet = 0.7f;
    live.spread = 0.5f;
    live.pitchOffsetSemis = 4.0f;
    live.choirBassDb = -2.0f;
    live.choirAirDb = 1.5f;
    live.formantMode = 1;
    live.formantShift = 0.85;
    live.formantMix = 0.8;
    live.humAmount = 0.35f;
    live.gateOverride = PL_POLY_GATE_FORCE_OPEN;

    /* Bulk path */
    pl_poly_engine_apply_build_config(eBulk, &cfg);
    pl_poly_engine_prepare(eBulk, 48000.0, 2, 256);
    pl_poly_engine_apply_live_params(eBulk, &live);

    /* Individual path */
    pl_poly_engine_set_fft_size(eInd, cfg.fftSize, cfg.osamp);
    pl_poly_engine_set_motor(eInd, cfg.motor);
    pl_poly_engine_set_psync_window_ms(eInd, cfg.psyncWindowMs);
    pl_poly_engine_set_multires_short_fft(eInd, cfg.multiResShortFft);
    pl_poly_engine_set_multires_split_hz(eInd, live.multiResSplitHz);
    pl_poly_engine_set_beatbox_bypass(eInd, cfg.beatboxBypass);
    pl_poly_engine_set_formant_lookahead(eInd, cfg.formantLookahead);
    pl_poly_engine_set_detector_sync_ms(eInd, cfg.detectorSyncMs);
    pl_poly_engine_set_detector_sync_mode(eInd, cfg.detectorSyncMode);
    pl_poly_engine_set_detector_sync_auto_ms(eInd, cfg.detectorSyncAutoMs);
    pl_poly_engine_set_sync_active_for_mode(eInd, cfg.syncActiveForMode);
    pl_poly_engine_prepare(eInd, 48000.0, 2, 256);

    pl_poly_engine_set_max_voices(eInd, live.maxVoices);
    pl_poly_engine_set_mix_mode(eInd, live.mixMode);
    pl_poly_engine_set_dry_wet(eInd, live.dryWet);
    pl_poly_engine_set_spread(eInd, live.spread);
    pl_poly_engine_set_reference(eInd, live.refMode);
    pl_poly_engine_set_pitch_snap(eInd, live.pitchSnapPct);
    pl_poly_engine_set_pitch_pull(eInd, live.pitchPullSec);
    pl_poly_engine_set_a4(eInd, live.a4);
    pl_poly_engine_set_fixed_reference_note(eInd, live.fixedReferenceNote);
    pl_poly_engine_set_glide_ms(eInd, live.glideMs);
    pl_poly_engine_set_choir_bass_db(eInd, live.choirBassDb);
    pl_poly_engine_set_choir_air_db(eInd, live.choirAirDb);
    pl_poly_engine_set_wet_attack_swell_ms(eInd, live.wetAttackSwellMs);
    pl_poly_engine_set_detector_driven(eInd, live.detectorDriven);
    pl_poly_engine_set_portamento_mode(eInd, live.portamentoMode);
    pl_poly_engine_set_phase_lock_mode(eInd, live.phaseLock);
    pl_poly_engine_set_formant_mode(eInd, live.formantMode);
    pl_poly_engine_set_formant_model(eInd, live.formantModel);
    pl_poly_engine_set_formant_shift(eInd, live.formantShift);
    pl_poly_engine_set_formant_mix(eInd, live.formantMix);
    hp.amount = live.humAmount;
    hp.timingMs = live.humTimingMs;
    hp.detuneCents = live.humDetuneCents;
    hp.scoop = live.humScoop;
    hp.dynamics = live.humDynamics;
    hp.formantSpreadPct = live.humFormantSpreadPct;
    hp.retriggerMs = live.humRetriggerMs;
    hp.voiceCharacterPct = live.humVoiceCharPct;
    pl_poly_engine_set_humanize(eInd, &hp);
    pl_poly_engine_set_lpc_order(eInd, live.lpcOrder);
    pl_poly_engine_set_pitch_offset_semitones(eInd, live.pitchOffsetSemis);
    pl_poly_engine_set_velocity_depth(eInd, live.velocityDepth);
    pl_poly_engine_set_mod_depth_cents(eInd, live.modDepthCents);
    pl_poly_engine_set_aftertouch_mode(eInd, live.aftertouchMode);
    pl_poly_engine_set_mod_wheel(eInd, live.modWheel);
    pl_poly_engine_set_channel_pressure(eInd, live.channelPressure);
    pl_poly_engine_set_env_adsr(eInd, live.envAttackMs, live.envDecayMs, live.envSustainPct,
                                live.envReleaseMs);
    pl_poly_engine_set_harmony_env_enabled(eInd, live.harmonyEnvEnabled);
    pl_poly_engine_set_gate_override(eInd, live.gateOverride);
    pl_poly_engine_set_voice_ceiling(eInd, live.voiceCeiling);
    for (v = 0; v < PL_MAX_VOICES; ++v)
        pl_poly_engine_set_voice_factor_override(eInd, v, live.ovrFactor[v], live.ovrValid[v]);
    pl_poly_engine_clear_harmony_pans(eInd);
    pl_poly_engine_set_unison_mode(eInd, live.unisonMode, live.unisonMonoMode);
    pl_poly_engine_set_multires_split_hz(eInd, live.multiResSplitHz);

    pl_poly_engine_note_on(eBulk, 60, 100);
    pl_poly_engine_note_on(eInd, 60, 100);

    inPtrs[0] = inBuf;
    inPtrs[1] = inBuf;
    outBulkPtrs[0] = outBulkL;
    outBulkPtrs[1] = outBulkR;
    outIndPtrs[0] = outIndL;
    outIndPtrs[1] = outIndR;

    for (b = 0; b < 16; ++b) {
        for (i = 0; i < 256; ++i) {
            const double t = (double)(b * 256 + i) / 48000.0;
            inBuf[i] = 0.25f * (float)sin(2.0 * 3.14159265358979323846 * 220.0 * t);
        }
        pl_poly_engine_process(eBulk, inPtrs, outBulkPtrs, 2, 256);
        pl_poly_engine_process(eInd, inPtrs, outIndPtrs, 2, 256);
        CHECK(memcmp(outBulkL, outIndL, sizeof(outBulkL)) == 0,
              "bulk vs individual L bit-identical");
        CHECK(memcmp(outBulkR, outIndR, sizeof(outBulkR)) == 0,
              "bulk vs individual R bit-identical");
    }

    pl_poly_engine_destroy(&eBulk);
    pl_poly_engine_destroy(&eInd);
}

int main(void)
{
    test_defaults();
    test_atomic_roundtrip();
    test_build_equal();
    test_bulk_vs_individual_parity();

    if (g_fails > 0) {
        fprintf(stderr, "engine_params_test: %d failure(s)\n", g_fails);
        return 1;
    }
    printf("engine_params_test: ALL PASS\n");
    return 0;
}
