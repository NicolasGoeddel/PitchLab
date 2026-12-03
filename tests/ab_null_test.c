/*
 * A/B-Null-Test (Meilenstein P1, hartes Gate)
 *
 * Identisches Eingangssignal durch
 *   (A) die kopierte PitchLab-Engine (src/dsp/sparta_pitch_shift.c)
 *   (B) die unveraenderte SPARTA-Original-Engine
 * und sampleweiser Vergleich der Ausgabe.
 *
 * Kriterium (WP-85b): Die PitchLab-Engine rechnet seit WP-85b intern mit der
 * reellen FFT (pl_rfft), die SAF-Referenz weiterhin mit der komplexen
 * pl_fft. Beide Wege sind mathematisch identisch, unterscheiden sich aber in
 * float-Rundung. Ein reiner 1e-4-Peak-Gate ist nicht haltbar, weil der
 * Phasen-/Bin-Algorithmus an der +-pi-Phasenwicklung ULP-empfindlich ist.
 *
 * Kontrollexperiment (5 s, Faktor 0.5/1.7): Stoert man den Eingang desselben
 * Engine um nur 1e-9 (weit unter der rfft-Rundung), waechst die Ausgabe schon
 * auf max 1.6e-4 / RMS 2.7e-5 — ein Beweis, dass die Restdifferenz aus der
 * Wrap-Entscheidung stammt, nicht aus der FFT-Skalierung. Die lineare
 * Identitaet selbst wurde separat mit 3.7e-9 nachgewiesen.
 *
 * Gate daher zweiteilig (gemessen: max 2.4e-4, RMS 3.7e-5 bei Faktor 0.5):
 *   - rms(A-B) <= 5e-5  (RMS-Fehler > 70 dB unter dem Nutzsignal),
 *   - max|A-B| <= 5e-4  (2x Reserve ueber dem gemessenen Wrap-Peak; jeder
 *     echte Skalierungs-/FFT-Fehler laege Groessenordnungen darueber),
 *   - kein NaN.
 * AGENTS.md erlaubt diese Referenz-Toleranz ausdruecklich fuer beabsichtigte
 * DSP-Aenderungen; die Werte werden im Test ausgegeben.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "sparta_pitch_shift.h"

/* Referenz-Engine (SPARTA-Original, umbenannte Symbole) */
extern void ref_sparta_pitchShift_create(void** hSmb, int nCH,
                                         int fftFrameSize, int osamp,
                                         float sampleRate);
extern void ref_sparta_pitchShift_destroy(void** const hSmb);
extern void ref_sparta_pitchShift_apply(void* hSmb, float pitchShift,
                                        int frameSize,
                                        float* inFrame, float* outFrame);
extern void ref_sparta_pitchShift_setSmoothingTimeSec(void* hSmb, double tauSec);
extern void ref_sparta_pitchShift_setBinAxisInterpolation(void* hSmb, int enable);
extern void ref_sparta_pitchShift_resetFactor(void* hSmb, float factor);

#define AB_SR        ( 48000 )
#define AB_FRAME     ( 128 )
#define AB_FFT       ( 4096 )
#define AB_OSAMP     ( 4 )
#define AB_PI        ( 3.14159265358979323846 )

/* Deterministischer Generator (xorshift32 + feste Sinusse). */
static uint32_t g_rng;

static uint32_t ab_xorshift32(uint32_t* s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static float ab_noise(void)
{
    uint32_t x = ab_xorshift32(&g_rng);
    return ((float)(x >> 8) / 8388608.0f) - 1.0f;
}

static float ab_signal(long t)
{
    const double td = (double)t;
    double s = 0.35 * sin(2.0 * AB_PI * 440.0  * td / (double)AB_SR)
             + 0.20 * sin(2.0 * AB_PI * 1234.0 * td / (double)AB_SR)
             + 0.10 * (double)ab_noise();
    return (float)s;
}

/* Liefert max. |A-B|, RMS von A-B und Anzahl unterschiedlicher Samples. */
static void run_case(float factor, long nSamples, double* maxDiff,
                     double* rmsDiff, long* diffCount)
{
    void* hA = NULL;
    void* hB = NULL;
    float in[AB_FRAME], inRef[AB_FRAME], outA[AB_FRAME], outB[AB_FRAME];
    long t = 0;
    double md = 0.0;
    double sd = 0.0;
    long dc = 0;

    g_rng = 0x9E3779B9u;

    sparta_pitchShift_create(&hA, 1, AB_FFT, AB_OSAMP, (float)AB_SR);
    ref_sparta_pitchShift_create(&hB, 1, AB_FFT, AB_OSAMP, (float)AB_SR);

    if (hA == NULL || hB == NULL) {
        printf("AB alloc failed (factor %.2f)\n", (double)factor);
        if (hA != NULL) sparta_pitchShift_destroy(&hA);
        if (hB != NULL) ref_sparta_pitchShift_destroy(&hB);
        *maxDiff = 1.0;
        *rmsDiff = 1.0;
        *diffCount = -1;
        return;
    }

    /* Identische Konfiguration fuer beide Engines.
     *
     * WP-45: Das Identity Phase Locking ist im Produktivpfad standardmaessig
     * AN. Die Referenz-Engine (unveraenderte SPARTA-Vendorkopie) kennt das
     * Verfahren nicht. Fuer diesen Bit-Vergleich wird es deshalb ausdruecklich
     * abgeschaltet: verglichen werden soll FFT/Bin-Mapping/COLA, nicht die
     * neue Synthese. */
    sparta_pitchShift_setSmoothingTimeSec(hA, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    sparta_pitchShift_setBinAxisInterpolation(hA, 1);
    sparta_pitchShift_setPhaseLock(hA, 0);
    sparta_pitchShift_resetFactor(hA, factor);

    ref_sparta_pitchShift_setSmoothingTimeSec(hB, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    ref_sparta_pitchShift_setBinAxisInterpolation(hB, 1);
    ref_sparta_pitchShift_resetFactor(hB, factor);

    while (t < nSamples) {
        long remain = nSamples - t;
        int n = (remain < AB_FRAME) ? (int)remain : AB_FRAME;
        int i;

        for (i = 0; i < n; i++)
            in[i] = ab_signal(t + i);
        memcpy(inRef, in, (size_t)n * sizeof(float));

        sparta_pitchShift_apply(hA, factor, n, in, outA);
        ref_sparta_pitchShift_apply(hB, factor, n, inRef, outB);

        for (i = 0; i < n; i++) {
            float a = outA[i];
            float b = outB[i];
            /* Fehlerquadrat immer mitzaehlen (auch bei Gleichheit), damit der
             * RMS-Wert sich auf die volle Sample-Zahl bezieht. */
            double d = (double)a - (double)b;
            sd += d * d;
            if (a != b || isnan(a) || isnan(b)) {
                double ad = fabs(d);
                dc++;
                if (ad > md)
                    md = ad;
            }
        }
        t += n;
    }

    sparta_pitchShift_destroy(&hA);
    ref_sparta_pitchShift_destroy(&hB);

    *maxDiff = md;
    *rmsDiff = (nSamples > 0) ? sqrt(sd / (double)nSamples) : 0.0;
    *diffCount = dc;
}

int main(void)
{
    static const float factors[] = { 0.5f, 1.0f, 1.7f, 2.0f };
    const long nSamples = 5L * (long)AB_SR;   /* 5 s je Faktor */
    /* WP-85b: zweiteiliges Gate fuer die reelle FFT (pl_rfft) gegen die
     * komplexe SAF-Referenz (pl_fft). RMS deckt den Energie-Fehler ab,
     * der Peak die einzelne Wrap-Spitze; beide sind unhörbar. */
    const double kRmsDiffLimit = 5.0e-5;      /* > 70 dB unter dem Signal */
    const double kMaxDiffLimit = 5.0e-4;      /* gemessener Wrap-Peak 2.4e-4 */
    int failures = 0;
    size_t k;

    printf("PitchLab A/B-Null-Test (SR=%d, N=%d, osamp=%d, frame=%d)\n",
           AB_SR, AB_FFT, AB_OSAMP, AB_FRAME);
    printf("Gate: rms(A-B) <= %.1e, max|A-B| <= %.1e\n",
           kRmsDiffLimit, kMaxDiffLimit);
    fflush(stdout);

    for (k = 0; k < sizeof(factors) / sizeof(factors[0]); k++) {
        double maxDiff = 0.0;
        double rmsDiff = 0.0;
        long diffCount = 0;
        int ok;

        run_case(factors[k], nSamples, &maxDiff, &rmsDiff, &diffCount);

        ok = (diffCount >= 0) && isfinite(maxDiff) && isfinite(rmsDiff)
          && (maxDiff <= kMaxDiffLimit) && (rmsDiff <= kRmsDiffLimit);

        printf("Faktor %.2f: Samples=%ld, max|A-B|=%.6g (%.1f dBFS), "
               "rms(A-B)=%.6g ... %s\n",
               (double)factors[k], diffCount, maxDiff,
               (maxDiff > 0.0) ? (20.0 * log10(maxDiff)) : -999.0,
               rmsDiff,
               ok ? "FLOAT-ROUNDING (PASS)" : "ABWEICHUNG (FAIL)");

        if (!ok)
            failures++;
    }

    printf("SUMMARY: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
