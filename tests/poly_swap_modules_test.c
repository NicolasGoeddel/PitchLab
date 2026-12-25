/*
 * PitchLab - Smoke test for split pl_poly_swap modules (WP-121 Stage 2).
 *
 * Verifies live-mirror parameter propagation across a reconfigure swap and
 * seqlock diagnostic snapshot consistency (pl_poly_swap_params.c /
 * pl_poly_swap_diag.c).
 */

#include "pl_poly_swap.h"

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

int main(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    float inBuf[256], outL[256], outR[256];
    const float* inPtrs[2] = {inBuf, inBuf};
    float* outPtrs[2] = {outL, outR};
    float cents[PL_HUMANIZE_MAX_VOICES];
    float delays[PL_HUMANIZE_MAX_VOICES];
    PL_PolyVoiceCounters ctrs;
    int b, i;

    CHECK(s != NULL, "swap create");
    if (s == NULL) return 1;

    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_prepare(s, 48000.0, 2, 256, 4096, 4, 4);

    /* Set non-default live params before triggering a structural swap. */
    pl_poly_swap_set_pitch_snap(s, 55.0f);
    pl_poly_swap_set_pitch_pull(s, 0.75f);
    pl_poly_swap_set_choir_bass_db(s, -2.5f);
    pl_poly_swap_set_choir_air_db(s, 3.0f);
    pl_poly_swap_set_formant_shift(s, 0.8);
    pl_poly_swap_set_formant_mix(s, 0.65);
    pl_poly_swap_set_lpc_order(s, 20);
    pl_poly_swap_note_on(s, 60, 100);

    /* Reconfigure FFT size and pump swap + priming until settled. */
    pl_poly_swap_reconfigure(s, 2048, 4);
    for (b = 0; b < 40; ++b) {
        pl_poly_swap_collect_garbage(s);
        for (i = 0; i < 256; ++i) {
            const double t = (double)(b * 256 + i) / 48000.0;
            inBuf[i] = 0.2f * (float)sin(2.0 * 3.14159265358979323846 * 220.0 * t);
        }
        pl_poly_swap_process(s, inPtrs, outPtrs, 2, 256);
    }

    CHECK(pl_poly_swap_active_fft(s) == 2048, "swap activated fft 2048");
    CHECK(fabsf(pl_poly_swap_get_pitch_snap(s) - 55.0f) < 1e-4f, "pitch_snap survived swap");
    CHECK(fabsf(pl_poly_swap_get_pitch_pull(s) - 0.75f) < 1e-4f, "pitch_pull survived swap");
    CHECK(fabsf(pl_poly_swap_get_choir_bass_db(s) - (-2.5f)) < 1e-4f,
          "choir_bass_db survived swap");
    CHECK(fabsf(pl_poly_swap_get_choir_air_db(s) - 3.0f) < 1e-4f, "choir_air_db survived swap");
    CHECK(fabs(pl_poly_swap_get_formant_shift(s) - 0.8) < 1e-6, "formant_shift survived swap");
    CHECK(fabs(pl_poly_swap_get_formant_mix(s) - 0.65) < 1e-6, "formant_mix survived swap");
    CHECK(pl_poly_swap_get_lpc_order(s) == 20, "lpc_order survived swap");

    /* Verify seqlock diag snapshots are consistent and finite. */
    memset(&ctrs, 0, sizeof(ctrs));
    pl_poly_swap_get_counters(s, &ctrs);
    CHECK(ctrs.voicesProcessed > 0, "diag voicesProcessed > 0");
    CHECK(isfinite(pl_poly_swap_last_wet_rms(s)), "diag wet rms finite");
    pl_poly_swap_get_humanize_telemetry(s, cents, delays, NULL, NULL);
    CHECK(isfinite(cents[0]) && isfinite(delays[0]), "diag humanize finite");

    pl_poly_swap_destroy(&s);
    if (g_fails > 0) {
        fprintf(stderr, "poly_swap_modules_test: %d failure(s)\n", g_fails);
        return 1;
    }
    printf("poly_swap_modules_test: ALL PASS\n");
    return 0;
}
