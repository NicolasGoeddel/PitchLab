/*
 * PitchLab - Smoke test for split pl_voice_pool modules (WP-121 Stage 3).
 *
 * Exercises lifecycle, ADSR, same-note re-attach, unison allocation, and
 * per-sample tick invariants across pl_voice_pool*.c directly.
 */

#include "pl_voice_pool.h"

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

int main(void)
{
    PL_VoicePool* pool = pl_voice_pool_create();
    PL_Voice* vo;
    int v1, v2, i;

    CHECK(pool != NULL, "pool create");
    if (pool == NULL) return 1;

    pl_voice_pool_set_max_voices(pool, 6);
    pl_voice_pool_set_env_adsr(pool, 5.0f, 10.0f, 70.0f, 40.0f);
    pl_voice_pool_prepare(pool, 48000.0, 2);

    v1 = pl_voice_pool_note_on_vel(pool, 60, 100, 1.0f);
    CHECK(v1 >= 0, "note_on allocates voice");
    for (i = 0; i < 400; ++i)
        pl_voice_pool_tick(pool);

    vo = pl_voice_pool_get_voice(pool, v1);
    CHECK(vo != NULL && vo->state == PL_VOICE_ACTIVE, "voice active");
    CHECK(isfinite(vo->gain) && vo->gain >= 0.0f, "gain finite");

    /* Release and immediately re-attach the same MIDI note. */
    pl_voice_pool_note_off(pool, 60);
    for (i = 0; i < 64; ++i)
        pl_voice_pool_tick(pool);
    v2 = pl_voice_pool_note_on_vel(pool, 60, 110, 1.0f);
    CHECK(v2 == v1, "same-note re-attach reuses releasing slot");

    /* Exercise unison allocation + reconciler. */
    pl_voice_pool_set_unison_mode(pool, PL_UNISON_2X);
    pl_voice_pool_note_on_unison(pool, 64, 100, 1.25f, 0, NULL);
    (void)pl_voice_pool_reconcile_unison(pool, 5.0f, 1, 1);
    CHECK(pl_voice_pool_active_count(pool) >= 2, "unison voices active");

    for (i = 0; i < 256; ++i)
        pl_voice_pool_tick(pool);

    pl_voice_pool_all_off(pool);
    pl_voice_pool_destroy(&pool);

    if (g_fails > 0) {
        fprintf(stderr, "voice_pool_tick_test: %d failure(s)\n", g_fails);
        return 1;
    }
    printf("voice_pool_tick_test: ALL PASS\n");
    return 0;
}
