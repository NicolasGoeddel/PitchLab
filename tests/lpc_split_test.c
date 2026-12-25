/*
 * PitchLab - Smoke test for split pl_lpc modules (WP-121 Stage 3).
 *
 * Exercises PL_LpcShared + PL_Lpc analyze/synthesize round-trip under both
 * Classic LPC and Cepstrum LPC (covering pl_lpc_shared.c, pl_lpc.c,
 * pl_lpc_synth.c directly).
 */

#include "pl_lpc.h"

#include <math.h>
#include <stdio.h>

static int g_fails = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__);                              \
            g_fails++;                                                                             \
        }                                                                                          \
    } while (0)

static void run_mode(int cepstrum, const char* label)
{
    PL_LpcShared* sh = pl_lpc_shared_create(1, 48000.0, 128);
    PL_Lpc* lpc = pl_lpc_create(1, 48000.0, 128);
    float in[128], resid[128], out[128];
    const float* inPtr[1] = {in};
    const float* resPtr[1] = {resid};
    float* resMut[1] = {resid};
    float* outPtr[1] = {out};
    double energy = 0.0;
    int b, i;

    CHECK(sh != NULL && lpc != NULL, label);
    if (sh == NULL || lpc == NULL) return;

    pl_lpc_shared_set_cepstrum_enabled(sh, cepstrum);
    pl_lpc_set_cepstrum_enabled(lpc, cepstrum);
    pl_lpc_shared_prepare(sh, 48000.0, 1, 128);
    pl_lpc_prepare(lpc, 48000.0, 1, 128);
    pl_lpc_attach_shared(lpc, sh);
    pl_lpc_set_factor(lpc, 1.25);

    for (b = 0; b < 32; ++b) {
        for (i = 0; i < 128; ++i) {
            const double t = (double)(b * 128 + i) / 48000.0;
            in[i] = 0.2f * (float)(sin(2.0 * 3.14159265358979323846 * 220.0 * t) +
                                   0.4 * sin(2.0 * 3.14159265358979323846 * 660.0 * t));
        }
        pl_lpc_shared_process(sh, inPtr, 1, 128);
        pl_lpc_analyze(lpc, inPtr, resMut, 1, 128);
        pl_lpc_synthesize(lpc, resPtr, outPtr, 1, 128);
        for (i = 0; i < 128; ++i) {
            CHECK(isfinite(out[i]), "LPC output finite");
            if (b >= 16) energy += (double)out[i] * (double)out[i];
        }
    }

    CHECK(energy > 1.0e-3, "LPC round-trip non-silent");
    pl_lpc_destroy(&lpc);
    pl_lpc_shared_destroy(&sh);
}

int main(void)
{
    run_mode(0, "classic LPC create");
    run_mode(1, "cepstrum LPC create");

    if (g_fails > 0) {
        fprintf(stderr, "lpc_split_test: %d failure(s)\n", g_fails);
        return 1;
    }
    printf("lpc_split_test: ALL PASS\n");
    return 0;
}
