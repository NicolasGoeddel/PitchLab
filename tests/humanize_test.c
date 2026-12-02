/*
 * PitchLab - Tests fuer das Voice-Humanizing (WP-82): HM1..HM5.
 *
 * Reines C11, ohne Host. Prueft Bypass-Bitidentitaet, Determinismus,
 * Mikro-Timing/Crossfade, Onset-Scoop/Drift und NaN-/Gain-Grenzen.
 */
#include "pl_humanize.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

#define SR ( 48000.0 )

static PL_HumanizeParams params(float amount, float timingMs, float detune,
                                float scoop, float dynamics)
{
    PL_HumanizeParams p;
    p.amount = amount;
    p.timingMs = timingMs;
    p.detuneCents = detune;
    p.scoop = scoop;
    p.dynamics = dynamics;
    return p;
}

/* HM1: amount = 0 ist ein bit-identischer Bypass. */
static void test_hm1_bypass(void)
{
    PL_Humanize* h = pl_humanize_create();
    float x[6];
    int i;

    printf("HM1 - Bit-identischer Bypass (amount = 0)\n");
    CHECK(h != NULL);
    if (h == NULL)
        return;
    CHECK(pl_humanize_prepare(h, SR) == 0);

    {
        PL_HumanizeParams p = params(0.0f, 30.0f, 30.0f, 1.0f, 1.0f);
        pl_humanize_set_params(h, &p);
    }
    for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i)
        pl_humanize_trigger_voice(h, i);
    pl_humanize_tick_frame(h, 128, 0xFFu);

    for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
        CHECK(pl_humanize_voice_semis(h, i) == 0.0f);
        CHECK(pl_humanize_voice_gain(h, i) == 1.0f);
    }

    x[0] = 0.0f;
    x[1] = -0.0f;
    x[2] = 0.5f;
    x[3] = -12345.25f;
    x[4] = 1.0e-30f;   /* denormal-nahe, aber bit-exakt zurueck */
    x[5] = INFINITY;   /* auch Sonderwerte bleiben unangetastet */
    for (i = 0; i < 6; ++i) {
        const float y = pl_humanize_process_sample(h, 0, x[i]);
        CHECK(memcmp(&x[i], &y, sizeof(float)) == 0);
    }

    pl_humanize_destroy(&h);
    CHECK(h == NULL);
}

/* HM2: identische Trigger/Bloecke liefern bit-identische Werte. */
static void test_hm2_determinism(void)
{
    PL_Humanize* a = pl_humanize_create();
    PL_Humanize* b = pl_humanize_create();
    PL_HumanizeParams p = params(0.9f, 25.0f, 18.0f, 0.8f, 0.7f);
    int block, i, v;
    int mismatch = 0;

    printf("HM2 - Determinismus\n");
    CHECK(a != NULL && b != NULL);
    if (a == NULL || b == NULL) {
        pl_humanize_destroy(&a);
        pl_humanize_destroy(&b);
        return;
    }
    CHECK(pl_humanize_prepare(a, SR) == 0);
    CHECK(pl_humanize_prepare(b, SR) == 0);
    pl_humanize_set_params(a, &p);
    pl_humanize_set_params(b, &p);

    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        pl_humanize_trigger_voice(a, v);
        pl_humanize_trigger_voice(b, v);
    }

    for (block = 0; block < 40; ++block) {
        float sa[PL_HUMANIZE_MAX_VOICES], sb[PL_HUMANIZE_MAX_VOICES];
        float ga[PL_HUMANIZE_MAX_VOICES], gb[PL_HUMANIZE_MAX_VOICES];

        pl_humanize_tick_frame(a, 128, 0xFFu);
        pl_humanize_tick_frame(b, 128, 0xFFu);
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            sa[v] = pl_humanize_voice_semis(a, v);
            sb[v] = pl_humanize_voice_semis(b, v);
            ga[v] = pl_humanize_voice_gain(a, v);
            gb[v] = pl_humanize_voice_gain(b, v);
            if (memcmp(&sa[v], &sb[v], sizeof(float)) != 0)
                mismatch = 1;
            if (memcmp(&ga[v], &gb[v], sizeof(float)) != 0)
                mismatch = 1;
        }
        for (i = 0; i < 128; ++i) {
            const float in = 0.2f * sinf(2.0f * 3.14159265f * 220.0f
                                         * (float)(block * 128 + i) / 48000.0f);
            for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
                const float ya = pl_humanize_process_sample(a, v, in);
                const float yb = pl_humanize_process_sample(b, v, in);
                if (memcmp(&ya, &yb, sizeof(float)) != 0)
                    mismatch = 1;
            }
        }
    }
    CHECK(mismatch == 0);

    pl_humanize_destroy(&a);
    pl_humanize_destroy(&b);
}

/* HM3: Mikro-Timing, Stimmen-Spreizung und klickfreier Crossfade. */
static void test_hm3_timing_and_crossfade(void)
{
    PL_Humanize* h = pl_humanize_create();
    PL_HumanizeParams p = params(1.0f, 20.0f, 0.0f, 0.0f, 0.0f);
    int v, i, n;
    int peakIdx[PL_HUMANIZE_MAX_VOICES];
    float delayMs[PL_HUMANIZE_MAX_VOICES];
    int spreadKeys[PL_HUMANIZE_MAX_VOICES];
    int distinct = 0;
    float maxJump = 0.0f;
    float prev = 0.0f;
    int havePrev = 0;
    const int preRoll = (int)(0.030 * SR);

    printf("HM3 - Mikro-Timing + klickfreier Crossfade\n");
    CHECK(h != NULL);
    if (h == NULL)
        return;
    CHECK(pl_humanize_prepare(h, SR) == 0);
    pl_humanize_set_params(h, &p);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
        pl_humanize_trigger_voice(h, v);

    /* Crossfade vollstaendig auslaufen lassen (25 ms), dann Impuls. */
    for (i = 0; i < preRoll; ++i) {
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
            (void)pl_humanize_process_sample(h, v, 0.0f);
    }

    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        float best = -1.0f;
        peakIdx[v] = -1;
        for (n = 0; n < 1500; ++n) {
            const float raw = (n == 0) ? 1.0f : 0.0f;
            const float y = pl_humanize_process_sample(h, v, raw);
            if (fabsf(y) > best) {
                best = fabsf(y);
                peakIdx[v] = n;
            }
        }
        delayMs[v] = (float)peakIdx[v] * 1000.0f / (float)SR;
        CHECK(peakIdx[v] > 0);
        CHECK(delayMs[v] <= 20.5f);
    }

    /* Mindestens drei klar verschiedene Ziel-Delays. */
    memset(spreadKeys, 0, sizeof(spreadKeys));
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        int k, seen = 0;
        const int key = (int)(delayMs[v] * 10.0f + 0.5f);
        for (k = 0; k < v; ++k)
            if (spreadKeys[k] == key)
                seen = 1;
        if (!seen) {
            spreadKeys[v] = key;
            ++distinct;
        } else {
            spreadKeys[v] = -1;
        }
    }
    CHECK(distinct >= 3);

    /* Re-Trigger waehrend eines laufenden Sinus: kein Sprung. */
    pl_humanize_reset(h);
    pl_humanize_set_params(h, &p);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
        pl_humanize_trigger_voice(h, v);
    for (i = 0; i < 4000; ++i) {
        const float in = 0.4f * sinf(2.0f * 3.14159265f * 220.0f
                                     * (float)i / 48000.0f);
        const float y = pl_humanize_process_sample(h, 0, in);
        if (havePrev) {
            const float j = fabsf(y - prev);
            if (j > maxJump)
                maxJump = j;
        }
        prev = y;
        havePrev = 1;
        if (i == 2000)
            pl_humanize_trigger_voice(h, 0);
    }
    printf("  INFO: maxJump=%.5f distinctDelays=%d\n",
           (double)maxJump, distinct);
    CHECK(maxJump < 0.25f);

    pl_humanize_destroy(&h);
}

/* HM4: Onset-Scoop startet negativ, laeuft glatt aus und bleibt begrenzt. */
static void test_hm4_scoop_and_drift(void)
{
    PL_Humanize* h = pl_humanize_create();
    PL_HumanizeParams p = params(1.0f, 0.0f, 20.0f, 1.0f, 0.0f);
    float initial = 0.0f;
    float at100ms = 0.0f;
    float finalSemis = 0.0f;
    int frame, allFinite = 1, allBounded = 1;

    printf("HM4 - Onset-Scoop + organischer Drift\n");
    CHECK(h != NULL);
    if (h == NULL)
        return;
    CHECK(pl_humanize_prepare(h, SR) == 0);
    pl_humanize_set_params(h, &p);
    pl_humanize_trigger_voice(h, 0);
    initial = pl_humanize_voice_semis(h, 0);

    /* Direkt nach dem Trigger muss der Scoop hoerbar von unten kommen. */
    CHECK(initial < -0.10f);

    /* 128 Samples pro Frame ~ 2,67 ms -> 100 ms nach ~38 Frames. */
    for (frame = 0; frame < 180; ++frame) {  /* ~480 ms */
        pl_humanize_tick_frame(h, 128, 0x01u);
        if (!isfinite(pl_humanize_voice_semis(h, 0)))
            allFinite = 0;
        if (fabsf(pl_humanize_voice_semis(h, 0)) > 0.45f)
            allBounded = 0;
        if (frame == 37)
            at100ms = pl_humanize_voice_semis(h, 0);
        finalSemis = pl_humanize_voice_semis(h, 0);
    }

    printf("  INFO: initial=%.4f st at100ms=%.4f st final=%.4f st\n",
           (double)initial, (double)at100ms, (double)finalSemis);
    CHECK(allFinite);
    CHECK(allBounded);
    CHECK(at100ms > initial + 0.05f);
    CHECK(fabsf(finalSemis) < 0.45f);

    pl_humanize_destroy(&h);
}

/* HM5: Gain-Grenzen und NaN-/Inf-Sicherheit. */
static void test_hm5_gain_and_nan(void)
{
    PL_Humanize* h = pl_humanize_create();
    PL_HumanizeParams p = params(1.0f, 10.0f, 20.0f, 1.0f, 1.0f);
    int v, frame;
    int gainOk = 1;
    int finiteOk = 1;

    printf("HM5 - Voice-Dynamics + NaN/Inf-Sicherheit\n");
    CHECK(h != NULL);
    if (h == NULL)
        return;
    CHECK(pl_humanize_prepare(h, SR) == 0);
    pl_humanize_set_params(h, &p);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
        pl_humanize_trigger_voice(h, v);

    for (frame = 0; frame < 120; ++frame) {
        pl_humanize_tick_frame(h, 128, 0xFFu);
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            const float g = pl_humanize_voice_gain(h, v);
            if (!(g >= 0.80f && g <= 1.25f))
                gainOk = 0;
            if (!finiteOk)
                continue;
            if (!isfinite(pl_humanize_process_sample(h, v, NAN)))
                finiteOk = 0;
            if (!isfinite(pl_humanize_process_sample(h, v, INFINITY)))
                finiteOk = 0;
            if (!isfinite(pl_humanize_process_sample(h, v,
                                                    0.25f * (float)v + 0.1f)))
                finiteOk = 0;
        }
    }
    CHECK(gainOk);
    CHECK(finiteOk);

    pl_humanize_destroy(&h);
}

int main(void)
{
    printf("humanize_test: Start\n");
    test_hm1_bypass();
    test_hm2_determinism();
    test_hm3_timing_and_crossfade();
    test_hm4_scoop_and_drift();
    test_hm5_gain_and_nan();
    printf("%s (%d Fehler)\n",
           (g_failures == 0) ? "HM1..HM5 BESTANDEN" : "FEHLER", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
