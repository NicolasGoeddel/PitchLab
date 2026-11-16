/*
 * PitchLab - WP-75: Test der neuronalen Formant-Inferenz (C11)
 *
 * Prueft die Eigenschaften, die im Audio-Pfad zaehlen:
 *   N1  Ausgabe ist endlich und im Einheitskreis geklemmt (|k| <= 0,999).
 *   N2  Bei Pitchfaktor 1 bleibt die Vorhersage nahe der Quelle (Identity
 *       ist antrainiert; gemessen wird der maximale Abstand).
 *   N3  Determinismus: gleicher Eingang -> gleiche Ausgabe, auch ueber zwei
 *       frische Instanzen.
 *   N4  Zeitliche Glaettung: nach einer Aenderung liegt die Ausgabe zwischen
 *       altem und neuem Ziel (kein Sprung), das Ziel wird aber nicht sofort
 *       erreicht.
 *   N5  Ungueltige Eingaben (NaN, Faktor 0) liefern endliche Werte.
 *   N6  Keine Allokation im Aufruf (RT-Guard; meldet, wenn der Mechanismus
 *       im Build nicht aktiv ist).
 *
 * Der Test wird nur bei PL_ENABLE_FORMANT_NN=ON gebaut (siehe
 * tests/CMakeLists.txt); bei OFF erscheint er als sichtbarer SKIP.
 */

#include "pl_formant_nn.h"

#include "pl_rt_guard.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_fail = 0;

static void check(int cond, const char* what)
{
    if (!cond) {
        printf("FAIL: %s\n", what);
        ++g_fail;
    } else {
        printf("  ok: %s\n", what);
    }
}

static int all_finite(const float* v, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite((double)v[i]))
            return 0;
    return 1;
}

static int all_clamped(const float* v, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!(fabsf(v[i]) <= (float)PL_FNN_K_MAX + 1.0e-6f))
            return 0;
    return 1;
}

/* Extremvektor (alle Vorzeichen, nahe am Einheitskreis) fuer Clamp/Stabilitaet. */
static void make_k(float* k, float scale)
{
    int i;
    for (i = 0; i < PL_FNN_K_COUNT; ++i)
        k[i] = scale * (float)cos(0.35 * (double)(i + 1));
}

/* Vokaltypischer Satz: die Mittelwerte des Trainingsdatensatzes (gerundet).
 * Nur damit ist die Aussage "bei Faktor 1 bleibt die Vorhersage nahe der
 * Quelle" belastbar; ein kuenstlicher Vektor liegt ausserhalb der
 * Trainingsverteilung und wuerde das Netz unnoetig weit auslenken. */
static const float k_realistic[PL_FNN_K_COUNT] = {
    0.87f, -0.24f, 0.011f, -0.112f, 0.001f, -0.083f,
    0.042f, -0.018f, 0.047f, -0.005f, 0.041f, -0.016f
};

int main(void)
{
    PL_FormantNN nn;
    float k[PL_FNN_K_COUNT];
    float k2[PL_FNN_K_COUNT];
    float out[PL_FNN_K_COUNT];
    float out2[PL_FNN_K_COUNT];
    float a1[PL_FNN_K_COUNT];
    float b1[PL_FNN_K_COUNT];
    float b2[PL_FNN_K_COUNT];
    float maxdiff;
    int i;

    printf("== WP-75 Formant-NN ==\n");

    /* N1 + N2: Faktor 1, vokaltypischer Vektor. */
    pl_formant_nn_init(&nn, 48000.0, PL_FNN_SMOOTH_MS);
    memcpy(k, k_realistic, sizeof(k));
    pl_formant_nn_predict(&nn, k, 1.0f, 128, out);
    check(all_finite(out, PL_FNN_K_COUNT), "N1 Ausgabe endlich (Faktor 1)");
    check(all_clamped(out, PL_FNN_K_COUNT), "N1 Ausgabe geklemmt (Faktor 1)");
    maxdiff = 0.0f;
    for (i = 0; i < PL_FNN_K_COUNT; ++i) {
        float d = fabsf(out[i] - k[i]);
        if (d > maxdiff)
            maxdiff = d;
    }
    printf("     max |out-k| bei Faktor 1 (vokaltypisch): %.4f\n",
           (double)maxdiff);
    check(maxdiff < 0.25f, "N2 Vorhersage nahe der Quelle (max < 0,25)");

    /* N3: Determinismus, auch ueber eine frische Instanz. */
    pl_formant_nn_reset(&nn);
    pl_formant_nn_predict(&nn, k, 1.0f, 128, out);
    pl_formant_nn_predict(&nn, k, 1.0f, 128, out2);
    check(memcmp(out, out2, sizeof(out)) == 0,
          "N3 gleicher Eingang -> gleiche Ausgabe");
    memset(out2, 0, sizeof(out2));
    {
        PL_FormantNN fresh;
        pl_formant_nn_init(&fresh, 48000.0, PL_FNN_SMOOTH_MS);
        pl_formant_nn_predict(&fresh, k, 1.0f, 128, out2);
        check(memcmp(out, out2, sizeof(out)) == 0,
              "N3 frische Instanz liefert dasselbe Ergebnis");
    }

    /* N4: Glaettung zwischen altem und neuem Ziel. */
    make_k(k, 0.85f);
    make_k(k2, -0.85f);
    pl_formant_nn_reset(&nn);
    pl_formant_nn_predict(&nn, k, 2.0f, 128, a1);      /* Ziel A, direkt gesetzt */
    pl_formant_nn_predict(&nn, k2, 2.0f, 128, b1);     /* ein Schritt Richtung B  */
    pl_formant_nn_reset(&nn);
    pl_formant_nn_predict(&nn, k2, 2.0f, 128, b2);     /* Ziel B, direkt gesetzt  */
    {
        int between = 1;
        int moved = 0;
        for (i = 0; i < PL_FNN_K_COUNT; ++i) {
            float lo = (a1[i] < b2[i]) ? a1[i] : b2[i];
            float hi = (a1[i] > b2[i]) ? a1[i] : b2[i];
            if (b1[i] < lo - 1.0e-4f || b1[i] > hi + 1.0e-4f)
                between = 0;
            if (fabsf(b1[i] - a1[i]) > 1.0e-5f)
                moved = 1;
        }
        check(between, "N4 Zwischenwert liegt zwischen altem und neuem Ziel");
        check(moved, "N4 Glaettung bewegt sich (kein Einfrieren)");
        check(memcmp(b1, b2, sizeof(b1)) != 0,
              "N4 Ziel wird nicht sprunghaft erreicht");
    }

    /* N1 auch bei extremen Eingaben (Clamp tatsaechlich wirksam). */
    for (i = 0; i < PL_FNN_K_COUNT; ++i)
        k[i] = (i & 1) ? 0.9999f : -0.9999f;
    pl_formant_nn_reset(&nn);
    pl_formant_nn_predict(&nn, k, 2.0f, 128, out);
    check(all_finite(out, PL_FNN_K_COUNT), "N1 Ausgabe endlich (Extremfall)");
    check(all_clamped(out, PL_FNN_K_COUNT), "N1 Clamp haelt |k| <= 0,999");

    /* N5: NaN und ungueltiger Faktor. */
    make_k(k, 0.5f);
    k[3] = NAN;
    pl_formant_nn_reset(&nn);
    pl_formant_nn_predict(&nn, k, 0.0f, 128, out);
    check(all_finite(out, PL_FNN_K_COUNT), "N5 NaN/Faktor 0 -> endliche Ausgabe");
    check(all_clamped(out, PL_FNN_K_COUNT), "N5 NaN/Faktor 0 -> geklemmt");

    /* N6: Keine Allokation im Aufruf. */
    make_k(k, 0.7f);
    pl_formant_nn_reset(&nn);
    pl_rt_guard_reset();
    pl_rt_guard_enter("formant_nn predict");
    for (i = 0; i < 10; ++i)
        pl_formant_nn_predict(&nn, k, 1.5f, 128, out);
    pl_rt_guard_exit();
    if (pl_rt_guard_mechanism_available()) {
        if (pl_rt_guard_violation_count() != 0) {
            const char* phase = NULL;
            const char* kind = NULL;
            int idx;
            for (idx = 0;
                 idx < pl_rt_guard_violation_count() && idx < 8; ++idx) {
                if (pl_rt_guard_violation_at(idx, &phase, &kind))
                    printf("     Verstoss %d: %s (%s)\n", idx,
                           kind ? kind : "?", phase ? phase : "?");
            }
        }
        check(pl_rt_guard_violation_count() == 0,
              "N6 keine Allokation/Freigabe im predict()");
    } else {
        printf("  skip: N6 (RT-Guard im Build nicht aktiv)\n");
    }

    if (g_fail == 0)
        printf("== OK ==\n");
    else
        printf("== %d FEHLER ==\n", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
