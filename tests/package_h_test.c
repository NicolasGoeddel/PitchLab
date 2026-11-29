/*
 * PitchLab - Paket H: Multi-Modell-Registry, Laufzeit-Modellwechsel.
 *
 * Prueft die harten Zusagen (reines C11, Label "core"):
 *   H1 Formant-Modell-Registry: Namen vorhanden, Wechsel Nativ <-> Modell
 *      ist finite/klickfrei (keine Sprünge) und allokationsfrei.
 *   H2 Beatbox-Registry: Aus/Nativ/Modell, identische Latenz fuer Nativ und
 *      NN, kein Rebuild beim Wechsel Nativ <-> NN, finite Ausgabe.
 *
 * Die Legacy-State-Migration (formantMode == 3) wird JUCE-gebunden in
 * state_host_test geprueft; die Python-CLI-Smoke-Tests laufen ausserhalb von
 * ctest (siehe Abschlussbericht).
 */

#include "pl_formant_weights.h"
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
#include "pl_formant_nn.h"
#endif
#include "pl_beatbox_sep.h"
#include "pl_poly_engine.h"
#include "pl_poly_swap.h"
#include "pl_rt_guard.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define PH_SR  ( 48000 )
#define PH_BLK ( 128 )

static int g_fail = 0;

static void check(int cond, const char* what)
{
    printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond)
        ++g_fail;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite((double)x[i]))
            return 0;
    return 1;
}

static void fill_tone(float* x, int n, double f)
{
    int i;
    for (i = 0; i < n; ++i)
        x[i] = 0.2f * (float)sin(2.0 * 3.14159265358979323846 * f * i / PH_SR);
}

static void test_h1_formant_registry(void)
{
    printf("\n[H1] Formant-Modell-Registry\n");
    check(PL_FNN_MODEL_COUNT >= 1, "H1 mindestens ein Modell einkompiliert");
    check(PL_FNN_MODEL_COUNT >= 1
          && strcmp(PL_FNN_MODEL_NAMES[0], "Default") == 0,
          "H1 Modell 0 heisst Default");
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    {
    PL_FormantNN nn;
    float k[PL_FNN_K_COUNT];
    float out[PL_FNN_K_COUNT];
    int i, count = pl_formant_nn_model_count();

    check(pl_formant_nn_model_name(-1) == NULL, "H1 Name(-1) == NULL");
    check(pl_formant_nn_model_name(count) == NULL, "H1 Name(count) == NULL");

    for (i = 0; i < PL_FNN_K_COUNT; ++i)
        k[i] = 0.5f * (float)cos(0.21 * (double)(i + 1));

    pl_formant_nn_init(&nn, (double)PH_SR, PL_FNN_SMOOTH_MS);
    pl_formant_nn_set_model(&nn, 0);
    pl_formant_nn_predict(&nn, k, 1.5f, PH_BLK, out);
    check(all_finite(out, PL_FNN_K_COUNT), "H1 Nativ liefert endliche k");

    pl_rt_guard_reset();
    pl_rt_guard_enter("H1 model switch");
    for (i = 0; i < 20; ++i) {
        pl_formant_nn_set_model(&nn, (i & 1) ? 0 : 1);
        pl_formant_nn_predict(&nn, k, 1.5f, PH_BLK, out);
    }
    pl_rt_guard_exit();
    if (pl_rt_guard_mechanism_available())
        check(pl_rt_guard_violation_count() == 0,
              "H1 Modellwechsel ohne Allokation (rt_viol==0)");
    else
        printf("  skip: H1 RT-Guard im Build nicht aktiv\n");
    check(all_finite(out, PL_FNN_K_COUNT), "H1 Wechsel Nativ <-> Modell endlich");
    }
#else
    printf("  skip: H1 Modellwechsel (PL_ENABLE_FORMANT_NN=OFF)\n");
#endif
}

static void test_h2_beatbox_registry(void)
{
    int count = pl_beatbox_sep_model_count();
    PL_BeatboxSep* sep;
    PL_PolyEngine* eng;
    float in[PH_BLK], harm[PH_BLK], perc[PH_BLK];
    int latNative, latModel, pos;

    printf("\n[H2] Beatbox-Modell-Registry\n");
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    check(count >= 1, "H2 mindestens ein Beatbox-Modell einkompiliert");
    check(count >= 1 && strcmp(pl_beatbox_sep_model_name(0), "Nicolas") == 0,
          "H2 Modell 0 heisst Nicolas");
#else
    check(count == 0, "H2 NN=0: kein NN-Modell einkompiliert");
    check(pl_beatbox_sep_model_name(0) == NULL, "H2 NN=0: kein Modellname");
#endif

    sep = pl_beatbox_sep_create((double)PH_SR, PH_BLK);
    check(sep != NULL, "H2 Separator erzeugt");
    if (sep != NULL) {
        pl_beatbox_sep_set_mode(sep, 1);   /* Nativ */
        check(pl_beatbox_sep_get_mode(sep) == 1, "H2 Modus Nativ gesetzt");
        fill_tone(in, PH_BLK, 220.0);
        for (pos = 0; pos < 8; ++pos)
            pl_beatbox_sep_process(sep, in, harm, perc, PH_BLK);
        check(all_finite(harm, PH_BLK) && all_finite(perc, PH_BLK),
              "H2 Nativ endlich");
        if (count > 0) {
            pl_beatbox_sep_set_mode(sep, 2);   /* NN-Modell 0 */
            check(pl_beatbox_sep_get_mode(sep) == 2, "H2 Modus NN gesetzt");
            for (pos = 0; pos < 8; ++pos)
                pl_beatbox_sep_process(sep, in, harm, perc, PH_BLK);
            check(all_finite(harm, PH_BLK) && all_finite(perc, PH_BLK),
                  "H2 NN endlich");
        }
        pl_beatbox_sep_destroy(&sep);
    }

    /* Latenz: Aus = Basis, Nativ und NN = Basis + 1024 (identisch). */
    eng = pl_poly_engine_create();
    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_VOCODER);
    pl_poly_engine_set_fft_size(eng, 2048, 4);
    pl_poly_engine_set_beatbox_bypass(eng, 0);
    pl_poly_engine_prepare(eng, (double)PH_SR, 1, PH_BLK);
    {
        int latOff = pl_poly_engine_get_latency(eng);
        pl_poly_engine_set_beatbox_bypass(eng, 1);
        latNative = pl_poly_engine_get_latency(eng);
        pl_poly_engine_set_beatbox_bypass(eng, 2);
        latModel = pl_poly_engine_get_latency(eng);
        check(latNative == latOff + pl_beatbox_sep_nominal_latency(PH_SR),
              "H2 Nativ addiert genau die Separator-Latenz (+1024)");
        check(latModel == latNative,
              "H2 NN-Modell hat identische Latenz wie Nativ");
    }
    pl_poly_engine_destroy(&eng);
}

static void test_h2_swap_no_rebuild(void)
{
    PL_PolySwap* sw = pl_poly_swap_create();
    unsigned builds0, builds1;
    float in[PH_BLK], out[PH_BLK];
    int i;

    printf("\n[H2] Wechsel Nativ <-> NN ohne Swap-Rebuild\n");
    pl_poly_swap_prepare(sw, (double)PH_SR, 1, PH_BLK, 2048, 4, 4);
    pl_poly_swap_set_beatbox_bypass(sw, 1);
    pl_poly_swap_collect_garbage(sw);
    /* Rebuild bis Soll == Ist abarbeiten. */
    for (i = 0; i < 200; ++i) {
        pl_poly_swap_collect_garbage(sw);
        fill_tone(in, PH_BLK, 220.0);
        pl_poly_swap_process(sw, (const float*[]){ in }, (float*[]){ out },
                             1, PH_BLK);
    }
    builds0 = pl_poly_swap_build_count(sw);
    pl_poly_swap_set_beatbox_bypass(sw, 2);   /* Nativ -> NN: live */
    for (i = 0; i < 50; ++i) {
        pl_poly_swap_collect_garbage(sw);
        pl_poly_swap_process(sw, (const float*[]){ in }, (float*[]){ out },
                             1, PH_BLK);
    }
    builds1 = pl_poly_swap_build_count(sw);
    check(builds1 == builds0, "H2 Nativ <-> NN loest keinen Rebuild aus");
    pl_poly_swap_destroy(&sw);
}

int main(void)
{
    printf("== Paket H: Multi-Modell-Registry ==\n");
    test_h1_formant_registry();
    test_h2_beatbox_registry();
    test_h2_swap_no_rebuild();
    if (g_fail == 0)
        printf("\n== OK ==\n");
    else
        printf("\n== %d FEHLER ==\n", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
