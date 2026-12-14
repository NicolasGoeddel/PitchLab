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
                                float scoop, float dynamics,
                                float formantSpreadPct)
{
    PL_HumanizeParams p;
    p.amount = amount;
    p.timingMs = timingMs;
    p.detuneCents = detune;
    p.scoop = scoop;
    p.dynamics = dynamics;
    p.formantSpreadPct = formantSpreadPct;
    p.retriggerMs = 0.0f;
    p.voiceCharacterPct = 0.0f;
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
        PL_HumanizeParams p = params(0.0f, 30.0f, 30.0f, 1.0f, 1.0f, 0.0f);
        pl_humanize_set_params(h, &p);
    }
    for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i)
        pl_humanize_trigger_voice(h, i);
    pl_humanize_tick_frame(h, 128, 0xFFFFu);

    for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
        float g[PL_HUMANIZE_MAX_VOICES];
        CHECK(pl_humanize_voice_semis(h, i) == 0.0f);
        CHECK(pl_humanize_voice_gain(h, i) == 1.0f);
        pl_humanize_get_telemetry(h, NULL, NULL, NULL, g);
        CHECK(g[i] == 1.0f);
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
    PL_HumanizeParams p = params(0.9f, 25.0f, 18.0f, 0.8f, 0.7f, 0.0f);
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

        pl_humanize_tick_frame(a, 128, 0xFFFFu);
        pl_humanize_tick_frame(b, 128, 0xFFFFu);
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
    PL_HumanizeParams p = params(1.0f, 20.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    int v, i, n;
    int peakIdx[PL_HUMANIZE_MAX_VOICES];
    float delayMs[PL_HUMANIZE_MAX_VOICES];
    int spreadKeys[PL_HUMANIZE_MAX_VOICES];
    int distinct = 0;
    float maxJump = 0.0f;
    float prev = 0.0f;
    int havePrev = 0;
    const int preRoll = (int)(0.060 * SR);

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
    PL_HumanizeParams p = params(1.0f, 0.0f, 20.0f, 1.0f, 0.0f, 0.0f);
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

    /* 128 Samples pro Frame ~ 2,67 ms -> 600 ms nach ~225 Frames. */
    for (frame = 0; frame < 225; ++frame) {  /* 600 ms */
        pl_humanize_tick_frame(h, 128, 0x01u);
        if (!isfinite(pl_humanize_voice_semis(h, 0)))
            allFinite = 0;
        if (fabsf(pl_humanize_voice_semis(h, 0)) > 2.60f)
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
    PL_HumanizeParams p = params(1.0f, 10.0f, 20.0f, 1.0f, 1.0f, 0.0f);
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
        pl_humanize_tick_frame(h, 128, 0xFFFFu);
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
    {
        float telemGain[PL_HUMANIZE_MAX_VOICES];
        int anyDeviation = 0;
        pl_humanize_get_telemetry(h, NULL, NULL, NULL, telemGain);
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            CHECK(isfinite(telemGain[v]));
            CHECK(telemGain[v] >= 0.70f && telemGain[v] <= 1.30f);
            if (fabsf(telemGain[v] - 1.0f) > 0.01f)
                anyDeviation = 1;
        }
        CHECK(anyDeviation);
    }
    CHECK(gainOk);
    CHECK(finiteOk);

    pl_humanize_destroy(&h);
}

/* HM6: Onset-Scoop bleibt fuer grosse Blockgroessen stabil & block-invariant. */
static void test_hm6_large_block_scoop_stability(void)
{
    static const int kBlocks[] = { 128, 256, 512, 1024, 2048, 4096 };
    const int nBlocks = (int)(sizeof(kBlocks) / sizeof(kBlocks[0]));
    int bi;

    printf("HM6 - Scoop-Stabilitaet bei grossen Blockgroessen (128..4096)\n");
    for (bi = 0; bi < nBlocks; ++bi) {
        const int bs = kBlocks[bi];
        PL_Humanize* h = pl_humanize_create();
        PL_HumanizeParams p = params(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
        int trig, f;
        int okBounds = 1, okSettle = 1;
        const int steps600ms = (int)((0.600 * SR + (double)(bs - 1)) / (double)bs);

        CHECK(h != NULL);
        if (h == NULL)
            continue;
        CHECK(pl_humanize_prepare(h, SR) == 0);
        pl_humanize_set_params(h, &p);

        for (trig = 0; trig < 20; ++trig) {
            pl_humanize_trigger_voice(h, 0);
            for (f = 0; f < steps600ms; ++f) {
                float c;
                pl_humanize_tick_frame(h, bs, 0x01u);
                c = pl_humanize_voice_semis(h, 0) * 100.0f;
                if (!isfinite(c) || c < -220.0f || c > 45.0f)
                    okBounds = 0;
            }
            if (fabsf(pl_humanize_voice_semis(h, 0) * 100.0f) > 0.25f)
                okSettle = 0;
        }
        CHECK(okBounds);
        CHECK(okSettle);
        pl_humanize_destroy(&h);
    }

    /* Blockgroessen-Invarianz: 8 x 128 Samples == 1 x 1024 Samples. */
    {
        PL_Humanize* a = pl_humanize_create();
        PL_Humanize* b = pl_humanize_create();
        PL_HumanizeParams p = params(1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
        int k;
        float ca, cb;

        CHECK(a != NULL && b != NULL);
        if (a != NULL && b != NULL) {
            CHECK(pl_humanize_prepare(a, SR) == 0);
            CHECK(pl_humanize_prepare(b, SR) == 0);
            pl_humanize_set_params(a, &p);
            pl_humanize_set_params(b, &p);
            pl_humanize_trigger_voice(a, 0);
            pl_humanize_trigger_voice(b, 0);

            for (k = 0; k < 8; ++k)
                pl_humanize_tick_frame(a, 128, 0x01u);
            pl_humanize_tick_frame(b, 1024, 0x01u);
            ca = pl_humanize_voice_semis(a, 0) * 100.0f;
            cb = pl_humanize_voice_semis(b, 0) * 100.0f;
            printf("  INFO: 8x128=%.4f ct vs 1x1024=%.4f ct\n",
                   (double)ca, (double)cb);
            CHECK(fabsf(ca - cb) < 0.05f);
        }
        pl_humanize_destroy(&a);
        pl_humanize_destroy(&b);
    }
}

/* HM7: Master-Amount skaliert Timing, Drift, Scoop, Dynamics & Telemetrie. */
static void test_hm7_amount_master_scaling(void)
{
    PL_Humanize* h01 = pl_humanize_create();
    PL_Humanize* h50 = pl_humanize_create();
    PL_Humanize* h100 = pl_humanize_create();
    PL_HumanizeParams p01  = params(0.01f, 20.0f, 20.0f, 1.0f, 1.0f, 0.0f);
    PL_HumanizeParams p50  = params(0.50f, 20.0f, 20.0f, 1.0f, 1.0f, 0.0f);
    PL_HumanizeParams p100 = params(1.00f, 20.0f, 20.0f, 1.0f, 1.0f, 0.0f);
    float c01[PL_HUMANIZE_MAX_VOICES], d01[PL_HUMANIZE_MAX_VOICES];
    float c50[PL_HUMANIZE_MAX_VOICES], d50[PL_HUMANIZE_MAX_VOICES];
    float c100[PL_HUMANIZE_MAX_VOICES], d100[PL_HUMANIZE_MAX_VOICES];
    float maxAbsCents01 = 0.0f;
    float maxGainDev01 = 0.0f;
    int f;

    printf("HM7 - Master-Amount-Skalierung (1%% / 50%% / 100%% + Bypass-Telemetrie)\n");
    CHECK(h01 != NULL && h50 != NULL && h100 != NULL);
    if (h01 == NULL || h50 == NULL || h100 == NULL) {
        pl_humanize_destroy(&h01);
        pl_humanize_destroy(&h50);
        pl_humanize_destroy(&h100);
        return;
    }

    CHECK(pl_humanize_prepare(h01, SR) == 0);
    CHECK(pl_humanize_prepare(h50, SR) == 0);
    CHECK(pl_humanize_prepare(h100, SR) == 0);
    pl_humanize_set_params(h01, &p01);
    pl_humanize_set_params(h50, &p50);
    pl_humanize_set_params(h100, &p100);

    pl_humanize_trigger_voice(h01, 1);
    pl_humanize_trigger_voice(h50, 1);
    pl_humanize_trigger_voice(h100, 1);

    pl_humanize_get_telemetry(h01, c01, d01, NULL, NULL);
    pl_humanize_get_telemetry(h50, c50, d50, NULL, NULL);
    pl_humanize_get_telemetry(h100, c100, d100, NULL, NULL);

    /* WP-99d: Die progressive Scoop-Kurve ist absichtlich nicht linear.
     * 50 % Amount bleibt deutlich kleiner als 100 %, aber mehr als ein
     * Viertel; das Delay skaliert weiterhin linear. */
    CHECK(fabsf(c50[1]) < fabsf(c100[1]));
    CHECK(fabsf(c50[1]) > 0.25f * fabsf(c100[1]));
    CHECK(fabsf(d50[1] - 0.5f * d100[1]) < 0.05f);
    CHECK(d01[1] <= 0.25f);

    /* Bei 1 % Amount und 512-Sample-Bloecken bleiben Pitch & Gain winzig. */
    for (f = 0; f < 60; ++f) {
        float c, gd;
        pl_humanize_tick_frame(h01, 512, 0x02u);
        c = fabsf(pl_humanize_voice_semis(h01, 1) * 100.0f);
        gd = fabsf(pl_humanize_voice_gain(h01, 1) - 1.0f);
        if (c > maxAbsCents01)
            maxAbsCents01 = c;
        if (gd > maxGainDev01)
            maxGainDev01 = gd;
    }
    printf("  INFO: amount=1%% maxCents=%.3f ct maxGainDev=%.5f delay=%.3f ms\n",
           (double)maxAbsCents01, (double)maxGainDev01, (double)d01[1]);
    CHECK(maxAbsCents01 < 1.2f);
    CHECK(maxGainDev01 < 0.005f);

    /* Bypass-Telemetrie liefert sofort 0, auch ohne weiteren Tick. */
    p100.amount = 0.0f;
    pl_humanize_set_params(h100, &p100);
    pl_humanize_get_telemetry(h100, c100, d100, NULL, NULL);
    CHECK(c100[1] == 0.0f);
    CHECK(d100[1] == 0.0f);

    pl_humanize_destroy(&h01);
    pl_humanize_destroy(&h50);
    pl_humanize_destroy(&h100);
}

/* HM8: alle 16 Stimmen gleich behandelt, Voice 0 ohne Null-Anker. */
static void test_hm8_16voice_equal_spread(void)
{
    PL_Humanize* h = pl_humanize_create();
    PL_HumanizeParams p = params(1.0f, 20.0f, 0.0f, 0.0f, 0.0f, 8.0f);
    float c[PL_HUMANIZE_MAX_VOICES];
    float d[PL_HUMANIZE_MAX_VOICES];
    float fp[PL_HUMANIZE_MAX_VOICES];
    int keys[PL_HUMANIZE_MAX_VOICES];
    int v, f, k, distinct = 0;
    static const int prefixes[4] = { 2, 4, 8, 16 };
    int pi;

    printf("HM8 - 16-Stimmen-Spreizung (Voice 0 gleich behandelt)\n");
    CHECK(h != NULL);
    if (h == NULL)
        return;
    CHECK(pl_humanize_prepare(h, SR) == 0);
    pl_humanize_set_params(h, &p);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
        pl_humanize_trigger_voice(h, v);

    /* 160 ms: deutlich mehr als die 30-ms-Glaettung. */
    for (f = 0; f < 60; ++f)
        pl_humanize_tick_frame(h, 128, 0xFFFFu);
    pl_humanize_get_telemetry(h, c, d, fp, NULL);

    /* Voice 0 muss einen echten, nicht-trivialen Formant-Versatz haben. */
    CHECK(fabsf(fp[0]) > 0.4f * 8.0f);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        const float sc = pl_humanize_voice_formant_scale(h, v);
        CHECK(isfinite(fp[v]));
        CHECK(fabsf(fp[v]) <= 8.01f);
        CHECK(isfinite(sc));
        CHECK(sc >= 0.85f && sc <= 1.15f);
        CHECK(isfinite(c[v]));
        CHECK(isfinite(d[v]));
        keys[v] = (int)floorf(fp[v] * 4.0f + 0.5f);
    }
    /* Mindestens 6 unterscheidbare Formant-Ziele ueber die 16 Stimmen. */
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        int seen = 0;
        for (k = 0; k < v; ++k)
            if (keys[k] == keys[v])
                seen = 1;
        if (!seen)
            ++distinct;
    }
    printf("  INFO: v0 fp=%.3f%% distinct=%d\n",
           (double)fp[0], distinct);
    CHECK(distinct >= 6);

    /* Praefix-Symmetrie um 0 %: N = 2, 4, 8, 16. */
    for (pi = 0; pi < 4; ++pi) {
        const int n = prefixes[pi];
        float sum = 0.0f;
        for (v = 0; v < n; ++v)
            sum += fp[v];
        sum /= (float)n;
        CHECK(fabsf(sum) < 0.35f * 8.0f);
    }

    /* WP-99c: 50 % Extrembereich. Die Exponentialkurve muss musikalisch
     * symmetrisch bleiben (ca. 0.6065 .. 1.6487), endlich sein und die
     * Praefix-Mittelwerte um 0 halten. */
    {
        float minFp = 1.0e9f, maxFp = -1.0e9f;
        p.formantSpreadPct = 50.0f;
        pl_humanize_set_params(h, &p);
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
            pl_humanize_trigger_voice(h, v);
        for (f = 0; f < 120; ++f)
            pl_humanize_tick_frame(h, 128, 0xFFFFu);
        pl_humanize_get_telemetry(h, NULL, NULL, fp, NULL);
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            const float sc = pl_humanize_voice_formant_scale(h, v);
            CHECK(isfinite(fp[v]));
            CHECK(fabsf(fp[v]) <= 50.01f);
            CHECK(isfinite(sc));
            CHECK(sc >= 0.55f && sc <= 1.80f);
            if (fabsf(fp[v]) > 0.5f)
                CHECK(fabsf(sc - expf(fp[v] * 0.01f)) <= 1.0e-4f);
            if (fp[v] < minFp) minFp = fp[v];
            if (fp[v] > maxFp) maxFp = fp[v];
        }
        printf("  INFO: 50 %% fp range %.2f .. %.2f\n",
               (double)minFp, (double)maxFp);
        CHECK(minFp <= -30.0f && maxFp >= 30.0f);
        for (pi = 0; pi < 4; ++pi) {
            const int n = prefixes[pi];
            float sum = 0.0f;
            for (v = 0; v < n; ++v)
                sum += fp[v];
            sum /= (float)n;
            CHECK(fabsf(sum) < 0.35f * 50.0f);
        }
    }

    pl_humanize_destroy(&h);
}

/* HM9: Bypass exakt 1.0; ungetriggerte Free-Stimmen konvergieren glatt. */
static void test_hm9_bypass_and_free_convergence(void)
{
    PL_Humanize* h = pl_humanize_create();
    PL_HumanizeParams p = params(1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 5.0f);
    float fp[PL_HUMANIZE_MAX_VOICES];
    int v, f;

    printf("HM9 - Formant-Bypass + Free-Mode-Konvergenz\n");
    CHECK(h != NULL);
    if (h == NULL)
        return;
    CHECK(pl_humanize_prepare(h, SR) == 0);
    pl_humanize_set_params(h, &p);

    /* KEIN Trigger: kontinuierliche Stimmen muessen trotzdem auseinanderlaufen. */
    for (f = 0; f < 40; ++f)
        pl_humanize_tick_frame(h, 128, 0xFFFFu);
    pl_humanize_get_telemetry(h, NULL, NULL, fp, NULL);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        const float sc = pl_humanize_voice_formant_scale(h, v);
        CHECK(isfinite(fp[v]));
        CHECK(fabsf(fp[v]) <= 5.01f);
        CHECK(isfinite(sc));
        CHECK(sc >= 0.95f && sc <= 1.05f);
    }
    CHECK(fp[0] < 0.0f);
    CHECK(fp[1] > 0.0f);
    CHECK(pl_humanize_voice_formant_scale(h, 0) != 1.0f);

    /* WP-99c: 50 % Free-Modus bleibt endlich und im Exponentialfenster. */
    p.formantSpreadPct = 50.0f;
    pl_humanize_set_params(h, &p);
    for (f = 0; f < 150; ++f)
        pl_humanize_tick_frame(h, 128, 0xFFFFu);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        const float sc = pl_humanize_voice_formant_scale(h, v);
        CHECK(isfinite(sc));
        CHECK(sc >= 0.55f && sc <= 1.80f);
    }

    /* Zurueck auf 0 %: alles faehrt sauber auf exakt 1.0 zurueck. */
    p.formantSpreadPct = 0.0f;
    pl_humanize_set_params(h, &p);
    for (f = 0; f < 150; ++f)
        pl_humanize_tick_frame(h, 128, 0xFFFFu);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
        CHECK(pl_humanize_voice_formant_scale(h, v) == 1.0f);

    /* amount = 0 ist ein exakter Bypass, auch bei Spread > 0. */
    p.amount = 0.0f;
    p.formantSpreadPct = 5.0f;
    pl_humanize_set_params(h, &p);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        pl_humanize_trigger_voice(h, v);
        CHECK(pl_humanize_voice_formant_scale(h, v) == 1.0f);
    }
    pl_humanize_tick_frame(h, 128, 0xFFFFu);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
        CHECK(pl_humanize_voice_formant_scale(h, v) == 1.0f);

    pl_humanize_destroy(&h);
}

/* HM10: Determinismus und NaN/Inf-Sicherheit der Formant-Spreizung. */
static void test_hm10_determinism_and_nan(void)
{
    PL_Humanize* a = pl_humanize_create();
    PL_Humanize* b = pl_humanize_create();
    PL_HumanizeParams p = params(1.0f, 12.0f, 8.0f, 0.5f, 0.4f, 50.0f);
    float fa[PL_HUMANIZE_MAX_VOICES], fb[PL_HUMANIZE_MAX_VOICES];
    int f, v, mismatch = 0, finiteOk = 1;

    printf("HM10 - Formant-Determinismus + NaN/Inf\n");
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
    for (f = 0; f < 50; ++f) {
        pl_humanize_tick_frame(a, 128, 0xFFFFu);
        pl_humanize_tick_frame(b, 128, 0xFFFFu);
    }
    pl_humanize_get_telemetry(a, NULL, NULL, fa, NULL);
    pl_humanize_get_telemetry(b, NULL, NULL, fb, NULL);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        const float sa = pl_humanize_voice_formant_scale(a, v);
        const float sb = pl_humanize_voice_formant_scale(b, v);
        if (memcmp(&sa, &sb, sizeof(float)) != 0)
            mismatch = 1;
        if (memcmp(&fa[v], &fb[v], sizeof(float)) != 0)
            mismatch = 1;
    }
    CHECK(mismatch == 0);

    /* WP-99c: 0 % bleibt exakt 1.0, auch nach dem 50-%-Lauf. */
    p.formantSpreadPct = 0.0f;
    pl_humanize_set_params(a, &p);
    for (f = 0; f < 150; ++f)
        pl_humanize_tick_frame(a, 128, 0xFFFFu);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
        CHECK(pl_humanize_voice_formant_scale(a, v) == 1.0f);

    /* Extreme / nicht-finite Eingaben bleiben endlich und im 50-%-Fenster. */
    p.formantSpreadPct = NAN;
    pl_humanize_set_params(a, &p);
    pl_humanize_tick_frame(a, 128, 0xFFFFu);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        const float sc = pl_humanize_voice_formant_scale(a, v);
        if (!isfinite(sc) || sc < 0.55f || sc > 1.80f)
            finiteOk = 0;
    }
    p.formantSpreadPct = INFINITY;
    pl_humanize_set_params(a, &p);
    pl_humanize_tick_frame(a, 128, 0xFFFFu);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        const float sc = pl_humanize_voice_formant_scale(a, v);
        if (!isfinite(sc) || sc < 0.55f || sc > 1.80f)
            finiteOk = 0;
    }
    CHECK(finiteOk);

    pl_humanize_destroy(&a);
    pl_humanize_destroy(&b);
}

/* HM11: klickfreie 0 % -> 80 %-Aktivierung mitten im Sinus und Live-Sweep
 * von Timing Spread auf 0 ms. */
static void test_hm11_clickfree_activation_and_live_timing(void)
{
    PL_Humanize* h = pl_humanize_create();
    PL_HumanizeParams p = params(0.0f, 15.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    const int voice = 1;
    const uint16_t mask = (uint16_t)(1u << voice);
    int phase, b, i;
    int havePrev = 0;
    float prev = 0.0f;
    float maxJump = 0.0f;
    float delayAfterOn = 0.0f;
    float delayAtEnd = 1.0f;
    long sampleIndex = 0;

    printf("HM11 - Klickfreie 0%%->80%%-Aktivierung + Live-Timing auf 0 ms\n");
    CHECK(h != NULL);
    if (h == NULL)
        return;
    CHECK(pl_humanize_prepare(h, SR) == 0);
    pl_humanize_set_params(h, &p);

    for (phase = 0; phase < 3; ++phase) {
        int blocks;
        if (phase == 1) {
            p.amount = 0.8f;
            p.timingMs = 15.0f;
            pl_humanize_set_params(h, &p);
        } else if (phase == 2) {
            p.timingMs = 0.0f;
            pl_humanize_set_params(h, &p);
        }
        blocks = (phase == 0) ? 4 : ((phase == 1) ? 24 : 16);
        for (b = 0; b < blocks; ++b) {
            pl_humanize_tick_frame(h, 128, mask);
            for (i = 0; i < 128; ++i) {
                const float in = 0.4f * sinf(2.0f * 3.14159265f * 220.0f
                                             * (float)sampleIndex / 48000.0f);
                const float y = pl_humanize_process_sample(h, voice, in);
                if (havePrev) {
                    const float j = fabsf(y - prev);
                    if (j > maxJump)
                        maxJump = j;
                }
                prev = y;
                havePrev = 1;
                ++sampleIndex;
            }
            if (phase == 1 && b == blocks - 1) {
                float d[PL_HUMANIZE_MAX_VOICES];
                pl_humanize_get_telemetry(h, NULL, d, NULL, NULL);
                delayAfterOn = d[voice];
            }
        }
    }

    {
        float d[PL_HUMANIZE_MAX_VOICES];
        pl_humanize_get_telemetry(h, NULL, d, NULL, NULL);
        delayAtEnd = d[voice];
    }
    printf("  INFO: maxJump=%.5f delayAfterOn=%.3f ms delayAtEnd=%.4f ms\n",
           (double)maxJump, (double)delayAfterOn, (double)delayAtEnd);
    CHECK(maxJump < 0.05f);
    CHECK(delayAfterOn > 0.1f);
    CHECK(delayAtEnd < 0.1f);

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
    test_hm6_large_block_scoop_stability();
    test_hm7_amount_master_scaling();
    test_hm8_16voice_equal_spread();
    test_hm9_bypass_and_free_convergence();
    test_hm10_determinism_and_nan();
    test_hm11_clickfree_activation_and_live_timing();
    printf("%s (%d Fehler)\n",
           (g_failures == 0) ? "HM1..HM11 BESTANDEN" : "FEHLER", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
