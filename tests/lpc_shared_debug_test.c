/*
 * PitchLab - WP-75: Test der beiden additiven Kern-Funktionen.
 *
 *   1. pl_lpc_shared_debug_k(): liest den geglaetteten k-Vektor der gemeinsamen
 *      Analyse aus; vor gefuelltem Fenster 0, danach order Werte mit |k| < 1.
 *   2. pl_lpc_set_auto_amount_enabled(): Default 1 = Kurve aktiv (Faktor 4 ->
 *      0,5); nach Abschalten liefert pl_lpc_auto_amount() konstant 1,0.
 *
 * Reines C11, haengt nur an pl_dsp.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_lpc.h"

#define SR       ( 48000 )
#define BLOCK    ( 512 )
#define PI_      ( 3.14159265358979323846 )

static int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("[FAIL] %s\n", msg); g_fail++; } \
    else { printf("[ OK ] %s\n", msg); } \
} while (0)

int main(void)
{
    PL_LpcShared* sh;
    float buf[BLOCK];
    const float* in[1];
    double k[PL_LPC_ORDER];
    int n, i, block;
    long total = 0;
    int gotAfter = 0;

    /* ---- Auto-Kurve: Default aktiv, abschaltbar ------------------------ */
    CHECK(fabs(pl_lpc_auto_amount(4.0) - 0.5) < 1e-12,
          "Default: Faktor 4 -> 0.5 (Auto-Kurve aktiv)");
    CHECK(fabs(pl_lpc_auto_amount(1.0) - 1.0) < 1e-12,
          "Default: Faktor 1 -> 1.0");
    pl_lpc_set_auto_amount_enabled(0);
    CHECK(fabs(pl_lpc_auto_amount(4.0) - 1.0) < 1e-12,
          "abgeschaltet: Faktor 4 -> 1.0");
    CHECK(fabs(pl_lpc_auto_amount(7.0) - 1.0) < 1e-12,
          "abgeschaltet: Faktor 7 -> 1.0");
    pl_lpc_set_auto_amount_enabled(1);
    CHECK(fabs(pl_lpc_auto_amount(4.0) - 0.5) < 1e-12,
          "wieder aktiviert: Faktor 4 -> 0.5");

    /* ---- gemeinsame Analyse: k-Vektor ---------------------------------- */
    sh = pl_lpc_shared_create(1, SR, BLOCK);
    CHECK(sh != NULL, "PL_LpcShared erzeugt");
    if (sh == NULL)
        return 1;

    memset(k, 0, sizeof(k));
    CHECK(pl_lpc_shared_debug_k(sh, k, PL_LPC_ORDER) == 0,
          "vor gefuelltem Fenster: 0 Werte");

    in[0] = buf;
    for (block = 0; block < 200; ++block) {
        for (i = 0; i < BLOCK; ++i) {
            double t = (double)(total + i);
            buf[i] = (float)(0.4 * sin(2.0 * PI_ * 220.0 * t / (double)SR));
        }
        pl_lpc_shared_process(sh, in, 1, BLOCK);
        total += BLOCK;

        if (pl_lpc_shared_window_full(sh)) {
            n = pl_lpc_shared_debug_k(sh, k, PL_LPC_ORDER);
            if (n > 0) {
                int ok = 1;
                for (i = 0; i < n; ++i) {
                    if (!isfinite(k[i]) || fabs(k[i]) >= 1.0)
                        ok = 0;
                }
                if (!ok) {
                    printf("[FAIL] k-Wert ausserhalb (-1,1) oder nicht endlich\n");
                    g_fail++;
                }
                gotAfter = 1;
                break;
            }
        }
    }
    CHECK(gotAfter, "nach gefuelltem Fenster: k-Vektor lesbar");
    n = pl_lpc_shared_debug_k(sh, k, 12);
    CHECK(n == 12, "maxOrder=12 liefert genau 12 Werte");
    n = pl_lpc_shared_debug_k(sh, k, PL_LPC_ORDER + 100);
    CHECK(n == PL_LPC_ORDER, "maxOrder gross -> auf Ordnung begrenzt");

    pl_lpc_shared_destroy(&sh);

    if (g_fail == 0) {
        printf("lpc_shared_debug_test: alle Pruefungen bestanden\n");
        return 0;
    }
    printf("lpc_shared_debug_test: %d Fehler\n", g_fail);
    return 1;
}
