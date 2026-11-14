/*
 * PitchLab - Transienten-Sonde: Belegtabelle (WP-47 Motoren-Bewertung)
 *
 * Der Test belegt gegen Faelle mit VORHER BEKANNTEM Ergebnis, dass die Sonde
 * (tests/support/pl_transient_probe.*) in die richtige Richtung und in der
 * richtigen Groessenordnung misst. Deterministisch, ohne Dateien, ohne Uhrzeit.
 *
 * FESTE ANNAHMEN
 *   SR       = 48000 Hz
 *   N        = 24000 Samples (0,5 s)
 *   ONSET    = 8001 (bewusst NICHT auf einem typischen FFT-Raster)
 *   Burst    = 1 ms breitbandig, Amplitude 0,8
 *
 * Die Schwellen unten sind aus der Physik der Testsignale begruendet, nicht
 * durch Probieren gruen gemacht. Siehe Kommentar je Fall.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_transient_probe.h"

#define SR          ( 48000 )
#define N           ( 24000 )
#define ONSET       ( 8001 )     /* krumm, kein FFT-Raster */
#define BURST_MS    ( 1.0f )
#define BURST_AMP   ( 0.8f )
#define SEED        ( 0x1234567u )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

/* Prueft, dass alle Gleitkommafelder des Ergebnisses endlich sind. */
static int result_finite(const PL_TransientResult* r)
{
    return isfinite(r->onset10Ms) && isfinite(r->onset50Ms)
        && isfinite(r->onset90Ms) && isfinite(r->precursorPower)
        && isfinite(r->attackPower) && isfinite(r->precursorDb)
        && isfinite(r->crestWet) && isfinite(r->crestDry)
        && isfinite(r->crestRatioDb) && isfinite(r->envelopeCorrelation)
        && isfinite(r->spectralFluxWet) && isfinite(r->spectralFluxDry)
        && isfinite(r->spectralFluxRatio);
}

/* Symmetrischer Boxcar (Mittelwert) - steht fuer eine lange, zentrierte
 * Analysefensterung. Symmetrisch = nicht kausal = erzeugt Vorlaeufer-Energie
 * VOR dem Anschlag; genau das ist der Preis eines langen Fensters. */
static void smear_boxcar(const float* in, float* out, int n, int win)
{
    const int half = win / 2;
    int i, j;

    for (i = 0; i < n; i++) {
        double sum = 0.0;
        int cnt = 0;
        for (j = i - half; j <= i + half; j++) {
            if (j >= 0 && j < n) {
                sum += (double)in[j];
                cnt++;
            }
        }
        out[i] = (cnt > 0) ? (float)(sum / (double)cnt) : 0.0f;
    }
}

/* Kausaler Ein-Pol-Tiefpass: verzoegert/verschleift die Hauptenergie, damit
 * der Anschlag zusaetzlich traege wird (laengere Anstiegszeit). */
static void one_pole_lp(const float* in, float* out, int n, double a)
{
    double y = 0.0;
    int i;

    for (i = 0; i < n; i++) {
        y += a * ((double)in[i] - y);
        out[i] = (float)y;
    }
}

/* Fuellt ein Ergebnis mit dem gemeinsamen Fall "Burst an ONSET". */
static void make_burst_case(float* dry, float* wet,
                            PL_TransientSpec* spec, int latency,
                            PL_TransientWorkspace* ws)
{
    pl_signal_burst(dry, N, SR, ONSET, BURST_MS, BURST_AMP, SEED);
    memcpy(wet, dry, (size_t)N * sizeof(float));
    pl_transient_spec_init(spec, SR);
    spec->trueOnsetSample = ONSET;
    spec->latencySamples  = latency;
    pl_transient_workspace_init(ws, PL_TRANSIENT_DEFAULT_FFT_SIZE, N);
}

/* ------------------------------------------------------------------ */
/* T1: Identitaet (trocken gegen trocken)                             */
/* ------------------------------------------------------------------ */
static void test_identity(void)
{
    float* dry = (float*)calloc((size_t)N, sizeof(float));
    float* wet = (float*)calloc((size_t)N, sizeof(float));
    PL_TransientSpec spec;
    PL_TransientWorkspace ws;
    PL_TransientResult r;
    int rc;
    char d[256];

    make_burst_case(dry, wet, &spec, 0, &ws);
    rc = pl_transient_measure(dry, wet, N, &spec, &ws, &r);

    printf("\n-- T1 Identitaet: Burst trocken gegen trocken --\n");
    printf("   onset10/50/90 = %.3f / %.3f / %.3f ms\n",
           r.onset10Ms, r.onset50Ms, r.onset90Ms);
    printf("   precursorDb = %.2f dB, corr = %.6f, crestRatio = %.3f dB, "
           "fluxRatio = %.6f\n",
           r.precursorDb, r.envelopeCorrelation, r.crestRatioDb,
           r.spectralFluxRatio);

    check(rc == PL_TRANSIENT_OK, "T1 Rueckgabe OK", NULL);
    check(result_finite(&r), "T1 alle Werte finit", NULL);
    /* 5-ms-RMS-Fenster verschmiert einen 1-ms-Burst um ~2,5 ms; |50 %
     * innerhalb 3 ms ist die physikalische Erwartung, nicht 0. */
    check(fabs(r.onset50Ms) <= 3.0, "T1 Einsatzzeit 50 % nahe 0", "<= 3 ms");
    /* Vor dem Anschlag liegt reine Stille -> Vorlaeufer mathematisch -inf,
     * praktisch am dB-Boden. */
    check(r.precursorDb <= -60.0, "T1 Vorlaeufer-Energie vernachlaessigbar",
          "<= -60 dB");
    /* Identische Puffer und gleiche Verankerung -> Korrelation 1. */
    check(r.envelopeCorrelation >= 0.999, "T1 Huellkurven-Korrelation ~1",
          ">= 0.999");
    check(fabs(r.crestRatioDb) <= 1.0e-6, "T1 Spitzenfaktor unveraendert",
          "~0 dB");
    check(fabs(r.spectralFluxRatio - 1.0) <= 1.0e-6,
          "T1 Spektralfluss unveraendert", "~1");

    snprintf(d, sizeof(d), "valid=%d frames=%d", r.valid, r.envelopeFrames);
    printf("   (%s)\n", d);

    pl_transient_workspace_destroy(&ws);
    free(dry);
    free(wet);
}

/* ------------------------------------------------------------------ */
/* T2: Kuenstlich verschmierter Pfad                                  */
/* ------------------------------------------------------------------ */
static void test_smear(void)
{
    float* dry   = (float*)calloc((size_t)N, sizeof(float));
    float* wet   = (float*)calloc((size_t)N, sizeof(float));
    float* tmp   = (float*)calloc((size_t)N, sizeof(float));
    PL_TransientSpec spec;
    PL_TransientWorkspace ws;
    PL_TransientResult rd, rs;
    int rcDry, rcSm;
    int box, i;
    double a;
    double riseDry, riseSm;
    char d[256];

    make_burst_case(dry, tmp, &spec, 0, &ws);
    (void)rcDry;

    /* Lange zentrierte Fensterung: 30 ms Boxcar (nicht kausal, Vorlaeufer)
     * plus kausaler Ein-Pol-Tiefpass (tau ~ 15 ms), damit der Anschlag
     * zusaetzlich traege wird. */
    box = (int)(0.030 * (double)SR);
    smear_boxcar(dry, tmp, N, box);
    a = 1.0 - exp(-1.0 / (0.015 * (double)SR));
    one_pole_lp(tmp, wet, N, a);
    for (i = 0; i < N; i++)
        wet[i] *= 2.0f;   /* Pegel grob nachziehen (nur Form zaehlt) */

    rcDry = pl_transient_measure(dry, dry, N, &spec, &ws, &rd);
    rcSm  = pl_transient_measure(dry, wet, N, &spec, &ws, &rs);

    riseDry = rd.onset90Ms - rd.onset10Ms;
    riseSm  = rs.onset90Ms - rs.onset10Ms;

    printf("\n-- T2 Verschmierter Pfad (30 ms Boxcar + 15 ms Tiefpass) --\n");
    printf("   precursorDb trocken = %.2f dB, verschmiert = %.2f dB\n",
           rd.precursorDb, rs.precursorDb);
    printf("   onset10/50/90 trocken      = %.3f / %.3f / %.3f ms\n",
           rd.onset10Ms, rd.onset50Ms, rd.onset90Ms);
    printf("   onset10/50/90 verschmiert  = %.3f / %.3f / %.3f ms\n",
           rs.onset10Ms, rs.onset50Ms, rs.onset90Ms);
    printf("   Anstiegsdauer 10->90 %%: trocken %.3f ms, verschmiert %.3f ms\n",
           riseDry, riseSm);
    printf("   crestRatio verschmiert = %.2f dB, corr = %.4f\n",
           rs.crestRatioDb, rs.envelopeCorrelation);

    check(rcDry == PL_TRANSIENT_OK && rcSm == PL_TRANSIENT_OK,
          "T2 beide Messungen OK", NULL);
    check(result_finite(&rs), "T2 alle Werte finit", NULL);
    /* Vorlaeufer: der zentrierte 30-ms-Kern legt Energie bis ~15 ms vor den
     * Anschlag. Die mittlere Vorlaeufer-/Anschlagsleistung muss daher deutlich
     * ueber dem (fast stillen) trockenen Fall liegen. */
    check(rs.precursorDb >= rd.precursorDb + 20.0,
          "T2 Vorlaeufer-Energie steigt deutlich", ">= +20 dB");
    check(rs.precursorDb > -45.0,
          "T2 Vorlaeufer-Energie messbar vorhanden", "> -45 dB");
    /* Der Anschlag wird traege: die 10->90-%-Anstiegsdauer waechst klar. */
    check(riseSm >= riseDry + 2.0,
          "T2 Anstiegsdauer wird laenger", ">= +2 ms");
    /* Peak-Erhalt sinkt: das lange Fenster flacht die Spitze ab. */
    check(rs.crestRatioDb <= -1.0, "T2 Spitzenfaktor sinkt", "<= -1 dB");

    snprintf(d, sizeof(d), "riseDry=%.3f riseSm=%.3f", riseDry, riseSm);
    printf("   (%s)\n", d);

    pl_transient_workspace_destroy(&ws);
    free(dry);
    free(wet);
    free(tmp);
}

/* ------------------------------------------------------------------ */
/* T3: Stille                                                        */
/* ------------------------------------------------------------------ */
static void test_silence(void)
{
    float* dry = (float*)calloc((size_t)N, sizeof(float));
    float* wet = (float*)calloc((size_t)N, sizeof(float));
    PL_TransientSpec spec;
    PL_TransientWorkspace ws;
    PL_TransientResult r;
    int rc;

    pl_transient_spec_init(&spec, SR);
    spec.trueOnsetSample = ONSET;
    spec.latencySamples  = 0;
    pl_transient_workspace_init(&ws, PL_TRANSIENT_DEFAULT_FFT_SIZE, N);

    rc = pl_transient_measure(dry, wet, N, &spec, &ws, &r);

    printf("\n-- T3 Stille --\n");
    printf("   rc=%d valid=%d precursorDb=%.1f\n",
           rc, r.valid, r.precursorDb);

    check(rc == PL_TRANSIENT_ERR_SILENT, "T3 Stille sauber signalisiert",
          "ERR_SILENT");
    check(r.valid == 0, "T3 valid=0", NULL);
    check(result_finite(&r), "T3 keine NaN/Inf", NULL);

    pl_transient_workspace_destroy(&ws);
    free(dry);
    free(wet);
}

/* ------------------------------------------------------------------ */
/* T4: Zu kurzer Puffer                                              */
/* ------------------------------------------------------------------ */
static void test_short(void)
{
    const int n = 100;
    float dry[100];
    float wet[100];
    PL_TransientSpec spec;
    PL_TransientWorkspace ws;
    PL_TransientResult r;
    int rc;

    memset(dry, 0, sizeof(dry));
    memset(wet, 0, sizeof(wet));
    pl_transient_spec_init(&spec, SR);
    spec.trueOnsetSample = 50;   /* Anschlagsfenster 20 ms passt nicht */
    spec.latencySamples  = 0;
    pl_transient_workspace_init(&ws, PL_TRANSIENT_DEFAULT_FFT_SIZE, n);

    rc = pl_transient_measure(dry, wet, n, &spec, &ws, &r);

    printf("\n-- T4 Zu kurzer Puffer (n=100) --\n");
    printf("   rc=%d\n", rc);

    check(rc == PL_TRANSIENT_ERR_SHORT, "T4 zu kurz signalisiert",
          "ERR_SHORT");
    check(result_finite(&r), "T4 keine NaN/Inf", NULL);

    pl_transient_workspace_destroy(&ws);
}

/* ------------------------------------------------------------------ */
/* T5: Dauerklang ohne Transiente                                    */
/* ------------------------------------------------------------------ */
static void test_steady(void)
{
    float* dry = (float*)calloc((size_t)N, sizeof(float));
    float* wet = (float*)calloc((size_t)N, sizeof(float));
    PL_TransientSpec spec;
    PL_TransientWorkspace ws;
    PL_TransientResult r;
    int rc, i;

    for (i = 0; i < N; i++) {
        const double x = 0.5 * sin(2.0 * 3.14159265358979 * 440.0
                                   * (double)i / (double)SR);
        dry[i] = (float)x;
        wet[i] = (float)x;
    }
    pl_transient_spec_init(&spec, SR);
    spec.trueOnsetSample = ONSET;
    spec.latencySamples  = 0;
    pl_transient_workspace_init(&ws, PL_TRANSIENT_DEFAULT_FFT_SIZE, N);

    rc = pl_transient_measure(dry, wet, N, &spec, &ws, &r);

    printf("\n-- T5 Dauerklang (Sinus, kein Anschlag) --\n");
    printf("   rc=%d valid=%d corr=%.3f\n", rc, r.valid,
           r.envelopeCorrelation);

    check(rc == PL_TRANSIENT_STEADY, "T5 Dauerklang als STEADY markiert",
          NULL);
    check(r.valid == 1, "T5 Werte trotzdem brauchbar", NULL);
    check(result_finite(&r), "T5 keine NaN/Inf", NULL);

    pl_transient_workspace_destroy(&ws);
    free(dry);
    free(wet);
}

/* ------------------------------------------------------------------ */
/* T6: Zwei verschiedene Latenzen                                    */
/* ------------------------------------------------------------------ */
static void test_latency(void)
{
    const int L1 = 64;
    const int L2 = 997;
    float* dry  = (float*)calloc((size_t)N, sizeof(float));
    float* wet1 = (float*)calloc((size_t)N, sizeof(float));
    float* wet2 = (float*)calloc((size_t)N, sizeof(float));
    PL_TransientSpec s1, s2;
    PL_TransientWorkspace ws1, ws2;
    PL_TransientResult r1, r2;
    int rc1, rc2;
    char d[200];

    pl_signal_burst(dry,  N, SR, ONSET,     BURST_MS, BURST_AMP, SEED);
    /* Derselbe Burst, aber im Nass-Pfad um L verzoegert (wie ein Pfad mit
     * Latenz L). Die deklarierte Latenz muss exakt diese Verzoegerung sein. */
    pl_signal_burst(wet1, N, SR, ONSET + L1, BURST_MS, BURST_AMP, SEED);
    pl_signal_burst(wet2, N, SR, ONSET + L2, BURST_MS, BURST_AMP, SEED);

    pl_transient_spec_init(&s1, SR);
    s1.trueOnsetSample = ONSET;
    s1.latencySamples  = L1;
    pl_transient_spec_init(&s2, SR);
    s2.trueOnsetSample = ONSET;
    s2.latencySamples  = L2;

    pl_transient_workspace_init(&ws1, PL_TRANSIENT_DEFAULT_FFT_SIZE, N);
    pl_transient_workspace_init(&ws2, PL_TRANSIENT_DEFAULT_FFT_SIZE, N);

    rc1 = pl_transient_measure(dry, wet1, N, &s1, &ws1, &r1);
    rc2 = pl_transient_measure(dry, wet2, N, &s2, &ws2, &r2);

    printf("\n-- T6 Zwei Latenzen (L1=%d, L2=%d) --\n", L1, L2);
    printf("   onset50 = %.4f ms (L1) vs %.4f ms (L2)\n",
           r1.onset50Ms, r2.onset50Ms);

    check(rc1 == PL_TRANSIENT_OK && rc2 == PL_TRANSIENT_OK,
          "T6 beide Messungen OK", NULL);
    check(fabs(r1.onset50Ms) <= 3.0 && fabs(r2.onset50Ms) <= 3.0,
          "T6 Einsatzzeit latenzkompensiert ~0", "<= 3 ms");
    /* Identische, nur verschobene Puffer -> gleiche relative Einsatzzeit.
     * Die Huellkurve wird mit 1 ms Hop abgetastet; zwei Anschlaege auf
     * unterschiedlichen Rasterpositionen koennen daher nur bis auf EINEN Hop
     * (48 Samples) gleich lokalisiert werden. Eine falsche Latenzanrechnung
     * waere dagegen 64 bzw. 997 Samples gross - unuebersehbar. */
    {
        const int hopSamples = SR / 1000;
        check(abs(r1.onset50Samples - r2.onset50Samples) <= hopSamples,
              "T6 Einsatzzeit unabhaengig von der Latenz", "<= 1 Hop (1 ms)");

        snprintf(d, sizeof(d), "d=%d Samples (Hop=%d)",
                 abs(r1.onset50Samples - r2.onset50Samples), hopSamples);
    }
    printf("   (%s)\n", d);

    pl_transient_workspace_destroy(&ws1);
    pl_transient_workspace_destroy(&ws2);
    free(dry);
    free(wet1);
    free(wet2);
}

/* ------------------------------------------------------------------ */
/* T7: Testsignal-Generatoren liefern brauchbares Material            */
/* ------------------------------------------------------------------ */
static void test_generators(void)
{
    float* buf = (float*)calloc((size_t)N, sizeof(float));
    double peak;
    int i, okAll = 1;

    printf("\n-- T7 Testsignal-Generatoren --\n");

    pl_signal_plosive(buf, N, SR, ONSET, BURST_MS, 140.0f, 200.0f);
    peak = 0.0;
    for (i = 0; i < N; i++) {
        if (!isfinite(buf[i])) okAll = 0;
        if (fabs((double)buf[i]) > peak) peak = fabs((double)buf[i]);
    }
    printf("   plosive:   peak=%.3f\n", peak);
    check(okAll && peak > 0.02, "T7 Plosiv endlich und hoerbar", NULL);

    pl_signal_percussive(buf, N, SR, 40.0f, SEED);
    peak = 0.0; okAll = 1;
    for (i = 0; i < N; i++) {
        if (!isfinite(buf[i])) okAll = 0;
        if (fabs((double)buf[i]) > peak) peak = fabs((double)buf[i]);
    }
    printf("   percussive: peak=%.3f\n", peak);
    check(okAll && peak > 0.05, "T7 perkussiver Abfall endlich/hoerbar", NULL);

    pl_signal_pluck(buf, N, SR, 196.0f, 0.996f, SEED);
    peak = 0.0; okAll = 1;
    for (i = 0; i < N; i++) {
        if (!isfinite(buf[i])) okAll = 0;
        if (fabs((double)buf[i]) > peak) peak = fabs((double)buf[i]);
    }
    printf("   pluck:     peak=%.3f\n", peak);
    check(okAll && peak > 0.02, "T7 gezupfte Saite endlich/hoerbar", NULL);

    free(buf);
}

int main(void)
{
    printf("Transienten-Sonde - Belegtabelle\n");
    printf("SR=%d N=%d ONSET=%d\n", SR, N, ONSET);

    test_identity();
    test_smear();
    test_silence();
    test_short();
    test_steady();
    test_latency();
    test_generators();

    printf("\n%s (%d Fehler)\n", g_fail == 0 ? "ALLE TESTS BESTANDEN"
                                             : "TESTS FEHLGESCHLAGEN",
           g_fail);
    return (g_fail == 0) ? 0 : 1;
}
