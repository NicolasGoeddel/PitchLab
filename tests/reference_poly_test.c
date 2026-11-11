/*
 * PitchLab - WP-46 Schritt 5: REFERENCE ueber den Poly-Motor.
 *
 * Dieser Test belegt die drei Zusagen aus Schritt 5:
 *
 *   N  Verhaltensneutralitaet der beiden neuen Bausteine. Zwei identisch
 *      konfigurierte Poly-Engines rendern dieselbe deterministische Szene;
 *      Engine B bekommt zusaetzlich in JEDEM Block ausdruecklich die neutralen
 *      Werte (Gate = PL_POLY_GATE_NEUTRAL, Faktor-Override = ungueltig).
 *      Die Ausgaben muessen byte-gleich sein.
 *
 *   F  Faktor-Exaktheit von REFERENCE: der bereits berechnete Referenzfaktor
 *      wird direkt in die Stimme geschrieben. Geprueft werden mehrere
 *      f0(input_1)/f0(input_2)-Verhaeltnisse; angegeben ist die Abweichung in
 *      Cent zwischen dem geglaetteten Stimmenfaktor und dem Soll-Verhaeltnis.
 *
 *   G  Gate folgt "voiced": bei tonalem Eingang oeffnet das Gate, bei
 *      untonalem schliesst es - mit der vorhandenen 10-ms-Blende.
 *
 *   S  Snap und Hold: der erste gueltige Referenzwert springt sofort auf den
 *      Soll-Faktor (kein Hochgleiten); faellt input_2 weg, bleibt der letzte
 *      gueltige Faktor stehen.
 *
 * Reines C11, ohne JUCE/Host. RT-Guard (tests/support/pl_rt_guard.h) liegt um
 * den Instanz-Pfad; der Test selbst darf allokieren.
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_voice_pool.h"
#include "pl_mix.h"        /* PL_MIX_GATE_FADE_MS */
#include "pl_latency.h"
#include "pl_rt_guard.h"

#define RP_SR      ( 48000 )
#define RP_BLOCK   ( 256 )
#define RP_MAX     ( 2 * RP_SR + 1024 )
#define RP_PI      ( 3.14159265358979323846 )

/* Szenenlaenge fuer die Faktor-/Hold-Messung (Detektion + Glide einschwingen). */
#define RP_SCENE   ( (RP_SR * 3) / 2 )
/* Snap-Messung: mindestens eine Sekunde, damit "erster gueltiger Wert" und
 * der eingeschwungene Zustand sicher erfasst sind. */
#define RP_SNAP_N  ( RP_SR )

static int g_failures = 0;

static void report(const char* tag, int ok, const char* detail)
{
    printf("  [%s] %-2s %s\n", ok ? "PASS" : "FAIL", tag,
           (detail != NULL) ? detail : "");
    if (!ok)
        g_failures++;
}

static double cents_between(double got, double want)
{
    if (got <= 0.0 || want <= 0.0)
        return 9999.0;
    return 1200.0 * log(got / want) / log(2.0);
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

static void fill_sine(float* dst, int n, int until, double f, float amp)
{
    int i;
    for (i = 0; i < n; i++)
        dst[i] = (i < until)
                     ? amp * (float)sin(2.0 * RP_PI * f * (double)i
                                        / (double)RP_SR)
                     : 0.0f;
}

/* ------------------------------------------------------------------ */
/*        Eine REFERENCE-Szene durch die Instanz rendern              */
/* ------------------------------------------------------------------ */

typedef struct {
    int   firstEverSample;   /* Sample, an dem refEver zuerst 1 wurde (-1) */
    float factorAtFirstEver; /* uiEffectiveFactor in genau diesem Block     */
    float factorAtEnd;       /* uiEffectiveFactor am Szenenende            */
    int   guardViolations;   /* RT-Guard-Verstoesse im Renderpfad          */
} RP_Render;

static void render_reference(PL_Instance* s, const PL_ParamBlock* b,
                             const float* in0, const float* in1,
                             float* out0, float* out1, int n,
                             RP_Render* r)
{
    int pos;

    if (r != NULL) {
        r->firstEverSample   = -1;
        r->factorAtFirstEver = 1.0f;
        r->factorAtEnd       = 1.0f;
        r->guardViolations   = 0;
    }

    pl_rt_guard_reset();
    for (pos = 0; pos < n; pos += RP_BLOCK) {
        const int len = (n - pos < RP_BLOCK) ? (n - pos) : RP_BLOCK;
        const float* in[2];
        float* out[2];
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        PL_UiState ui;
        int no = 0;

        in[0] = in0 + pos;
        in[1] = in1 + pos;
        out[0] = out0 + pos;
        out[1] = out1 + pos;

        pl_rt_guard_enter("reference_poly render");
        pl_instance_begin_block(s, b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();

        memset(&ui, 0, sizeof(ui));
        pl_instance_get_ui(s, &ui);

        if (r != NULL) {
            if (r->firstEverSample < 0 && ui.refEver != 0) {
                r->firstEverSample   = pos + len;
                r->factorAtFirstEver = ui.effectiveFactor;
            }
            r->factorAtEnd = ui.effectiveFactor;
        }
    }

    if (r != NULL)
        r->guardViolations = pl_rt_guard_violation_count();
}

static PL_Instance* make_reference_instance(const PL_ParamBlock* b)
{
    PL_Instance* s = pl_instance_create();
    if (s == NULL)
        return NULL;
    if (pl_instance_prepare(s, RP_SR, RP_BLOCK, 2, 2, b) != 0) {
        pl_instance_destroy(&s);
        return NULL;
    }
    return s;
}

/* ------------------------------------------------------------------ */
/*        F: Faktor-Exaktheit und S: Snap/Hold (Instanzpfad)          */
/* ------------------------------------------------------------------ */

static float g_in0[RP_MAX];
static float g_in1[RP_MAX];
static float g_out0[RP_MAX];
static float g_out1[RP_MAX];

static uint32_t g_rng = 0x2468ACE1u;

static float rng_noise(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return ((float)(x >> 8) / 8388608.0f) - 1.0f;
}

static double rms_range(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    if (to <= from)
        return 0.0;
    for (i = from; i < to; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(to - from));
}

static void test_factor_exact(void)
{
    /* Anteil input_2 relative zu input_1 = 220 Hz. */
    static const struct { double fRef; double want; } cases[] = {
        { 110.0, 0.5 },     /* halbe Tonhoehe  */
        { 165.0, 0.75 },    /* Quarte          */
        { 440.0, 2.0 },     /* Oktave          */
        {  55.0, 0.25 }     /* zwei Oktaven    */
    };
    const int nCases = (int)(sizeof(cases) / sizeof(cases[0]));
    char detail[420];
    int k;

    for (k = 0; k < nCases; k++) {
        PL_ParamBlock b;
        PL_Instance* s;
        RP_Render r;
        double cents, got;
        int ok;

        block_defaults(&b);
        b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
        b.value[PL_PARAM_DRY_WET]      = 100.0f;
        b.value[PL_PARAM_A4]           = 440.0f;

        fill_sine(g_in0, RP_SCENE, RP_SCENE, 220.0, 0.5f);
        fill_sine(g_in1, RP_SCENE, RP_SCENE, cases[k].fRef, 0.5f);
        memset(g_out0, 0, (size_t)RP_SCENE * sizeof(float));
        memset(g_out1, 0, (size_t)RP_SCENE * sizeof(float));

        s = make_reference_instance(&b);
        if (s == NULL) {
            report("F", 0, "create()/prepare() fehlgeschlagen");
            continue;
        }
        memset(&r, 0, sizeof(r));
        render_reference(s, &b, g_in0, g_in1, g_out0, g_out1, RP_SCENE, &r);
        pl_instance_destroy(&s);

        got   = (double)r.factorAtEnd;
        cents = cents_between(got, cases[k].want);
        ok = (fabs(cents) <= 5.0) && (r.guardViolations == 0);

        snprintf(detail, sizeof(detail),
                 "input_1=220 Hz, input_2=%.1f Hz: Faktor %.6f (Soll %.4f), "
                 "Abweichung %+.2f Cent, RT-Verstoesse %d",
                 cases[k].fRef, got, cases[k].want, cents,
                 r.guardViolations);
        report("F", ok, detail);
    }
}

static void test_snap_and_hold(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    RP_Render r;
    const double want = 0.5;
    double centsSnap;
    int ok;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;
    b.value[PL_PARAM_A4]           = 440.0f;

    /* input_1 bleibt 220 Hz, input_2 liefert 110 Hz bis zur Haelfte, danach
     * Stille -> der Faktor muss stehen bleiben (Hold). */
    fill_sine(g_in0, RP_SCENE, RP_SCENE, 220.0, 0.5f);
    fill_sine(g_in1, RP_SCENE, RP_SCENE / 2, 110.0, 0.5f);
    memset(g_out0, 0, (size_t)RP_SCENE * sizeof(float));
    memset(g_out1, 0, (size_t)RP_SCENE * sizeof(float));

    s = make_reference_instance(&b);
    if (s == NULL) {
        report("S", 0, "create()/prepare() fehlgeschlagen");
        return;
    }
    memset(&r, 0, sizeof(r));
    render_reference(s, &b, g_in0, g_in1, g_out0, g_out1, RP_SCENE, &r);
    pl_instance_destroy(&s);

    centsSnap = cents_between((double)r.factorAtFirstEver, want);
    /* "Hold" heisst: der zuletzt gueltige Faktor bleibt stehen (nicht 1,0).
     * Die Detektion selbst ist auf wenige Cent genau; dieselbe 5-Cent-Schwelle
     * wie bei der Faktor-Exaktheit ist deshalb das passende Mass. */
    ok = (r.firstEverSample >= 0)
         && (fabs(centsSnap) <= 5.0)       /* sofort auf dem Soll, kein Glide */
         && (fabs(cents_between((double)r.factorAtEnd, want)) <= 5.0)
         && (r.guardViolations == 0);

    {
        char detail[320];
        snprintf(detail, sizeof(detail),
                 "erste gueltige Referenz bei Sample %d: Faktor %.6f "
                 "(Soll %.4f, %+.2f Cent); Ende nach input_2-Stille: %.6f "
                 "(Hold), RT-Verstoesse %d",
                 r.firstEverSample, (double)r.factorAtFirstEver, want,
                 centsSnap, (double)r.factorAtEnd, r.guardViolations);
        report("S", ok, detail);
    }
}

/* ------------------------------------------------------------------ */
/*        G: Gate folgt voiced (direkt an der Poly-Engine)            */
/* ------------------------------------------------------------------ */

static void test_gate_from_voiced(void)
{
    PL_PolyEngine* e;
    float inL[RP_BLOCK];
    float inR[RP_BLOCK];
    float outL[RP_BLOCK];
    float outR[RP_BLOCK];
    double phase = 0.0;
    int n;
    int voicedAt = -1, openAt = -1, closeAt = -1;
    long long total = 0;
    int i;
    const float gateStep = 1.0f
        / (PL_MIX_GATE_FADE_MS * 0.001f * (float)RP_SR);

    e = pl_poly_engine_create();
    if (e == NULL) {
        report("G", 0, "Engine create() fehlgeschlagen");
        return;
    }
    pl_poly_engine_set_fft_size(e, 1024, 4);
    pl_poly_engine_prepare(e, RP_SR, 2, RP_BLOCK);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FROM_VOICED);
    pl_poly_engine_hold_note(e, 69);
    pl_poly_engine_set_voice_factor_override(e, 0, 1.0f, 1);

    /* 100 Bloecke untonal (Gate schliesst), dann 100 tonal, dann wieder
     * untonal. Der lineare 10-ms-Fade wird aus den Gain-Werten am Blockanfang
     * und -ende auf den Sample-Zeitpunkt interpoliert. */
    for (n = 0; n < 300; ++n) {
        const int voiced = (n >= 100 && n < 200) ? 1 : 0;
        const float* pin[2];
        float* pout[2];
        const float gatePrev = pl_poly_engine_gate_gain(e);
        float gate;
        int k;

        for (i = 0; i < RP_BLOCK; ++i) {
            phase += 2.0 * RP_PI * 220.0 / (double)RP_SR;
            if (phase > 2.0 * RP_PI)
                phase -= 2.0 * RP_PI;
            inL[i] = 0.4f * (float)sin(phase);
            inR[i] = inL[i];
        }

        pl_poly_engine_set_detected_f0(e, voiced ? 220.0f : 0.0f, voiced);
        if (voiced && voicedAt < 0)
            voicedAt = (int)total;

        pin[0] = inL; pin[1] = inR;
        pout[0] = outL; pout[1] = outR;
        pl_poly_engine_process(e, (const float* const*)pin, pout, 2, RP_BLOCK);

        gate = pl_poly_engine_gate_gain(e);

        if (voiced && openAt < 0 && gatePrev < 1.0f && gate >= 1.0f) {
            k = (int)ceilf((1.0f - gatePrev) / gateStep);
            if (k < 0) k = 0;
            if (k > RP_BLOCK) k = RP_BLOCK;
            openAt = (int)total + k;
        }
        if (!voiced && n >= 200 && closeAt < 0
            && gatePrev > 0.0f && gate <= 0.0f) {
            k = (int)ceilf(gatePrev / gateStep);
            if (k < 0) k = 0;
            if (k > RP_BLOCK) k = RP_BLOCK;
            closeAt = (int)total + k;
        }

        total += RP_BLOCK;
    }
    pl_poly_engine_destroy(&e);

    {
        const double riseMs = (openAt >= 0 && voicedAt >= 0)
            ? 1000.0 * (double)(openAt - voicedAt) / (double)RP_SR : -1.0;
        const double fallMs = (closeAt >= 0)
            ? 1000.0 * (double)(closeAt - 200 * RP_BLOCK) / (double)RP_SR : -1.0;
        const int ok = (openAt >= 0) && (closeAt >= 0)
                       && (riseMs >= 9.0) && (riseMs <= 11.0)
                       && (fallMs >= 9.0) && (fallMs <= 11.0);
        char detail[280];
        snprintf(detail, sizeof(detail),
                 "tonal ab Sample %d -> Gate offen nach %.2f ms; untonal -> "
                 "geschlossen nach %.2f ms (linearer Fade, Soll %.1f ms)",
                 voicedAt, riseMs, fallMs, (double)PL_MIX_GATE_FADE_MS);
        report("G", ok, detail);
    }
}

/* ------------------------------------------------------------------ */
/*        G2: untonaler Eingang schliesst das Gate                     */
/* ------------------------------------------------------------------ */

/* input_1 = Rauschen (Detektor meldet nicht "voiced"), input_2 = Ton.
 * Der Effektanteil muss im eingeschwungenen Zustand praktisch stumm sein. */
static void test_gate_noise(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    RP_Render r;
    double rms;
    int i;
    int ok;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;
    b.value[PL_PARAM_A4]           = 440.0f;

    g_rng = 0x2468ACE1u;
    for (i = 0; i < RP_SNAP_N; ++i)
        g_in0[i] = 0.5f * rng_noise();
    fill_sine(g_in1, RP_SNAP_N, RP_SNAP_N, 220.0, 0.5f);
    memset(g_out0, 0, (size_t)RP_SNAP_N * sizeof(float));
    memset(g_out1, 0, (size_t)RP_SNAP_N * sizeof(float));

    s = make_reference_instance(&b);
    if (s == NULL) {
        report("G2", 0, "create()/prepare() fehlgeschlagen");
        return;
    }
    memset(&r, 0, sizeof(r));
    render_reference(s, &b, g_in0, g_in1, g_out0, g_out1, RP_SNAP_N, &r);
    pl_instance_destroy(&s);

    /* Letztes Viertel: Detektion und Gate-Blende sind sicher eingeschwungen. */
    rms = rms_range(g_out0, (RP_SNAP_N * 3) / 4, RP_SNAP_N);
    ok = (rms < 1e-4) && (r.guardViolations == 0);

    {
        char detail[240];
        snprintf(detail, sizeof(detail),
                 "input_1 = Rauschen -> Wet-RMS %.6f (< 0.0001, Gate zu), "
                 "RT-Verstoesse %d", rms, r.guardViolations);
        report("G2", ok, detail);
    }
}

/* ------------------------------------------------------------------ */
/*        N: neutrale Bausteine sind byte-identisch                   */
/* ------------------------------------------------------------------ */

static uint32_t n_xs(uint32_t* st)
{
    uint32_t x = *st;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *st = x;
    return x;
}

/* Rendert eine deterministische Szene mit zwei Stimmen. explicitNeutral setzt
 * in jedem Block zusaetzlich die neutralen Werte der beiden neuen Bausteine. */
static void render_neutral_scene(int explicitNeutral, float* outL, float* outR,
                                 int n)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    uint32_t st = 0x12345678u;
    int pos;
    int v;

    if (e == NULL)
        return;

    pl_poly_engine_set_fft_size(e, 1024, 4);
    pl_poly_engine_prepare(e, RP_SR, 2, RP_BLOCK);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_set_max_voices(e, 4);
    pl_poly_engine_hold_note(e, 60);
    pl_poly_engine_note_on(e, 67, 100);

    for (pos = 0; pos < n; pos += RP_BLOCK) {
        const int len = (n - pos < RP_BLOCK) ? (n - pos) : RP_BLOCK;
        const float* in[2];
        float* out[2];
        const int voiced = ((pos / RP_BLOCK) % 7) < 5;
        const float f0 = 200.0f + 20.0f * (float)((pos / RP_BLOCK) % 5);
        int i;

        if (explicitNeutral) {
            pl_poly_engine_set_gate_override(e, PL_POLY_GATE_NEUTRAL);
            for (v = 0; v < PL_MAX_VOICES; ++v)
                pl_poly_engine_set_voice_factor_override(e, v, 1.0f, 0);
        }
        pl_poly_engine_set_detected_f0(e, voiced ? f0 : 0.0f, voiced);

        /* Eingang deterministisch mischen; outL/outR sind die Ziele. */
        for (i = 0; i < len; ++i) {
            const uint32_t x = n_xs(&st);
            const double t = (double)(pos + i);
            const double tone = 0.30 * sin(2.0 * RP_PI * 220.0 * t
                                           / (double)RP_SR);
            const double noise = ((double)(x >> 8) / 8388608.0) - 1.0;
            outL[pos + i] = (float)(tone + 0.05 * noise);
        }
        /* Input getrennt vom Ausgabeziel: kleiner Scratch pro Block. */
        {
            float scr[RP_BLOCK];
            for (i = 0; i < len; ++i)
                scr[i] = outL[pos + i];
            in[0] = scr;
            in[1] = scr;
            out[0] = outL + pos;
            out[1] = outR + pos;
            pl_poly_engine_process(e, (const float* const*)in, out, 2, len);
        }
    }
    pl_poly_engine_destroy(&e);
}

static void test_neutral_bits(void)
{
    static float aL[RP_MAX], aR[RP_MAX], bL[RP_MAX], bR[RP_MAX];
    const int n = RP_BLOCK * 120;
    int sameL, sameR;
    uint32_t hA = 2166136261u, hB = 2166136261u;
    int i;

    memset(aL, 0, sizeof(aL));
    memset(aR, 0, sizeof(aR));
    memset(bL, 0, sizeof(bL));
    memset(bR, 0, sizeof(bR));

    render_neutral_scene(0, aL, aR, n);
    render_neutral_scene(1, bL, bR, n);

    sameL = (memcmp(aL, bL, (size_t)n * sizeof(float)) == 0);
    sameR = (memcmp(aR, bR, (size_t)n * sizeof(float)) == 0);

    for (i = 0; i < n; ++i) {
        uint32_t bits;
        memcpy(&bits, &aL[i], sizeof(bits));
        hA ^= bits; hA *= 16777619u;
        memcpy(&bits, &bL[i], sizeof(bits));
        hB ^= bits; hB *= 16777619u;
    }

    {
        char detail[280];
        snprintf(detail, sizeof(detail),
                 "ohne Setter vs. explizit neutral: links %s, rechts %s, "
                 "Hash %08x/%08x (%d Samples)",
                 sameL ? "byte-gleich" : "ABWEICHUNG",
                 sameR ? "byte-gleich" : "ABWEICHUNG",
                 hA, hB, n);
        report("N", sameL && sameR && hA == hB, detail);
    }
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("PitchLab WP-46 Schritt 5 - REFERENCE ueber den Poly-Motor "
           "(SR=%d)\n", RP_SR);
    fflush(stdout);

    test_neutral_bits();
    test_factor_exact();
    test_snap_and_hold();
    test_gate_from_voiced();
    test_gate_noise();

    printf("reference_poly: %d Fehler\n", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
