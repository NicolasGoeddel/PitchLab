/*
 * PitchLab - Test der pitch-synchronen FFT-Engine (dritter Motor).
 *
 * Reines C11, gegen pl_dsp. Prueft:
 *   P1  Grundfunktion: Verschiebung um Faktor 2 ergibt die doppelte Tonhoehe,
 *       Faktor 1 die gleiche (jeweils ueber Nulldurchgaenge gemessen).
 *   P2  Stetigkeit: kein NaN/Inf, keine Allokation im Audio-Pfad (RT-Guard).
 *   P3  Latenz: gemeldete Latenz ist ueber verschiedene Tonhoehen KONSTANT und
 *       der gemessene Impuls-Einsatz liegt genau auf diesem Wert (130 vs 440 Hz).
 *   P4  Fensterbegrenzung: eine hohe Obergrenze erlaubt ein laengeres Fenster
 *       als eine niedrige (Parameter wirkt).
 *   P5  Stille: Ausgang bleibt endlich und (bis auf Rundung) null.
 */
#include "pl_psync.h"
#include "pl_poly_engine.h"
#include "support/pl_rt_guard.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PL_SR      ( 48000.0 )
#define PL_BLOCK   ( 128 )
#define PL_N       ( 96000 )

static int g_fail = 0;

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_fail;                                                  \
        }                                                              \
    } while (0)

/* Frequenzschaetzung ueber Nulldurchgaenge (aufsteigend). */
static double estimate_freq(const float* x, int n, double sr)
{
    int i, cross = 0;
    double first = -1.0, last = -1.0;
    for (i = 1; i < n; ++i) {
        if (x[i - 1] <= 0.0f && x[i] > 0.0f) {
            double t = (double)(i - 1)
                     + (-(double)x[i - 1]) / ((double)x[i] - (double)x[i - 1]);
            if (first < 0.0) first = t;
            last = t;
            cross++;
        }
    }
    if (cross < 2) return 0.0;
    return (double)(cross - 1) * sr / (last - first);
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!(isfinite(x[i])))
            return 0;
    return 1;
}

/* ---- WP-71: Meshelfer fuer die Formantkette ---------------------------- */

/* Formantband (F1) gegen Hoehenband: das etablierte Mass aus
 * psola_formant_test.c (Band-Ratio, NICHT Spektralschwerpunkt). */
#define PSY_FORMANT_F0   ( 137.0 )
#define PSY_FORMANT_HZ   ( 1040.0 )
#define PSY_BAND_LO      ( 800.0 )
#define PSY_BAND_HI      ( 1400.0 )
#define PSY_HIGH_LO      ( 1700.0 )
#define PSY_HIGH_HI      ( 2600.0 )
#define PSY_N3           ( 3 * (int)PL_SR )   /* 3 s fuer den Umschalttest */

static double psy_goertzel(const float* x, int from, int len, double hz)
{
    const double w = 2.0 * M_PI * hz / PL_SR;
    const double c = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * M_PI * (double)i
                                           / (double)(len - 1));
        s0 = x[from + i] * win + c * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / (double)len;
}

static double psy_band_peak_db(const float* x, int from, int len,
                               double lo, double hi)
{
    double best = -200.0, hz;
    for (hz = lo; hz <= hi; hz += 25.0) {
        const double db = 20.0 * log10(psy_goertzel(x, from, len, hz) + 1.0e-12);
        if (db > best)
            best = db;
    }
    return best;
}

static double psy_formant_ratio(const float* x, int from, int len)
{
    return psy_band_peak_db(x, from, len, PSY_BAND_LO, PSY_BAND_HI)
         - psy_band_peak_db(x, from, len, PSY_HIGH_LO, PSY_HIGH_HI);
}

/* Harmonische von 137 Hz mit Formantberg bei 1040 Hz und 2500 Hz. */
static void psy_make_voice137(float* dst, int n)
{
    int i, k;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / PL_SR;
        double v = 0.0;
        for (k = 1; k <= 24; ++k) {
            const double fk = PSY_FORMANT_F0 * (double)k;
            double amp = 1.0 / (1.0 + pow((fk - PSY_FORMANT_HZ) / 150.0, 2.0));
            amp *= 1.0 / (1.0 + pow((fk - 2500.0) / 500.0, 2.0));
            amp /= (double)k;
            v += amp * sin(2.0 * M_PI * fk * t);
        }
        dst[i] = (float)(0.25 * v);
    }
}

/* Saegezahn-Summensatz (glottal, Huellberge) wie psola_formant_switch_test. */
static void psy_make_saw110(float* dst, int n)
{
    int i, k;
    double peak = 0.0;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / PL_SR;
        double v = 0.0;
        for (k = 1; k <= 30; ++k) {
            const double fk = 110.0 * (double)k;
            double amp = 1.0 / (1.0 + pow((fk - 700.0) / 120.0, 2.0));
            amp *= 1.0 / (1.0 + pow((fk - 1200.0) / 150.0, 2.0));
            amp *= 1.0 / (1.0 + pow((fk - 2500.0) / 400.0, 2.0));
            amp /= (double)k;
            v += amp * sin(2.0 * M_PI * fk * t);
        }
        dst[i] = (float)v;
        if (fabs(v) > peak)
            peak = fabs(v);
    }
    if (peak > 0.0) {
        const double g = 0.25 / peak;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

static double psy_rms_range(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    if (to <= from)
        return 0.0;
    for (i = from; i < to; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(to - from));
}

static double psy_db(double x)
{
    return 20.0 * log10(x + 1.0e-12);
}

static double psy_max_step(const float* x, int from, int to)
{
    double best = 0.0;
    int i;
    if (from < 1)
        from = 1;
    for (i = from; i < to; ++i) {
        const double d = fabs((double)x[i] - (double)x[i - 1]);
        if (d > best)
            best = d;
    }
    return best;
}

/* Rendert eine PSYNC-Poly-Engine. formantMode 0=aus, 1=bewahren.
 * switchAt < 0: keine Umschaltung; >= 0: Umschalten aus->an an diesem Sample.
 * guard != 0: RT-Guard um process(). Rueckgabe: RMS ab 1 s. */
static double psy_render_poly(const float* in, float* out, int n, int motor,
                              int formantMode, int switchAt, double detF0,
                              int note, int guard)
{
    PL_PolyEngine* eng = pl_poly_engine_create();
    const float* pin[1];
    float* pout[1];
    int pos, switched = 0;

    if (eng == NULL)
        return -1.0;
    pl_poly_engine_set_motor(eng, motor);
    pl_poly_engine_set_psync_window_ms(eng, 40);
    pl_poly_engine_prepare(eng, PL_SR, 1, PL_BLOCK);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_a4(eng, 440.0f);
    pl_poly_engine_set_fixed_reference_note(eng, 69);
    pl_poly_engine_set_formant_mode(eng, formantMode);
    pl_poly_engine_note_on(eng, note, 100);
    pl_poly_engine_set_detected_f0(eng, (float)detF0, 1);

    memset(out, 0, (size_t)n * sizeof(float));
    if (guard)
        pl_rt_guard_reset();
    for (pos = 0; pos < n; pos += PL_BLOCK) {
        const int len = (PL_BLOCK < n - pos) ? PL_BLOCK : (n - pos);
        if (switchAt >= 0 && !switched && pos >= switchAt) {
            pl_poly_engine_set_formant_mode(eng, 1);
            switched = 1;
        }
        pin[0] = in + pos;
        pout[0] = out + pos;
        if (guard) pl_rt_guard_enter("psync formant");
        pl_poly_engine_process(eng, pin, pout, 1, len);
        if (guard) pl_rt_guard_exit();
        pl_poly_engine_set_detected_f0(eng, (float)detF0, 1);
    }
    pl_poly_engine_destroy(&eng);
    return psy_rms_range(out, 1 * (int)PL_SR, n);
}

/* Impuls-Einsatz ueber die PSYNC-Poly-Engine (Formant aus/an). Belegt, dass
 * die Formantkette KEINE eigene Verzoegerung hinzufuegt (Onset identisch). */
static int first_onset(const float* x, int n, float thr);  /* definiert unten */
static int psy_impulse_engine(double f0, int formantMode)
{
    float* in = (float*)calloc(PL_N, sizeof(float));
    float* out = (float*)calloc(PL_N, sizeof(float));
    PL_PolyEngine* eng = pl_poly_engine_create();
    const float* pin[1];
    float* pout[1];
    int pos, onset;

    if (in == NULL || out == NULL || eng == NULL) {
        free(in); free(out); pl_poly_engine_destroy(&eng);
        return -1;
    }
    in[0] = 1.0f;
    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_PSYNC);
    pl_poly_engine_set_psync_window_ms(eng, 40);
    pl_poly_engine_prepare(eng, PL_SR, 1, PL_BLOCK);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_a4(eng, 440.0f);
    pl_poly_engine_set_fixed_reference_note(eng, 69);
    pl_poly_engine_set_formant_mode(eng, formantMode);
    pl_poly_engine_note_on(eng, 69, 100);
    pl_poly_engine_set_detected_f0(eng, (float)f0, 1);
    for (pos = 0; pos < PL_N; pos += PL_BLOCK) {
        const int len = (PL_BLOCK < PL_N - pos) ? PL_BLOCK : (PL_N - pos);
        pin[0] = in + pos;
        pout[0] = out + pos;
        pl_poly_engine_process(eng, pin, pout, 1, len);
        pl_poly_engine_set_detected_f0(eng, (float)f0, 1);
    }
    onset = first_onset(out, PL_N, 1.0e-3f);
    pl_poly_engine_destroy(&eng);
    free(in);
    free(out);
    return onset;
}

/* Rendert eine Sinus-Eingabe durch die Engine. Rueckgabe: gemeldete Latenz. */
static int render_sine(double f0, float factor, int windowMs,
                       float* out, int n)
{
    PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, windowMs);
    float inbuf[PL_BLOCK];
    const float* pin[1];
    float* pout[1];
    int pos, i, lat;

    if (p == NULL) { printf("create failed\n"); return -1; }
    pl_psync_set_factor(p, factor);
    pl_psync_set_period(p, (float)(PL_SR / f0));
    lat = pl_psync_latency(p);

    for (pos = 0; pos < n; pos += PL_BLOCK) {
        int len = (PL_BLOCK < n - pos) ? PL_BLOCK : (n - pos);
        for (i = 0; i < len; ++i)
            inbuf[i] = 0.3f * (float)sin(2.0 * M_PI * (f0 / PL_SR)
                                         * (double)(pos + i));
        pin[0] = inbuf;
        pout[0] = out + pos;
        pl_psync_process(p, pin, pout, 1, len);
    }
    pl_psync_destroy(&p);
    return lat;
}

/* Erster Ausgangs-Index mit |x| ueber der Schwelle (Impuls-Antwort). */
static int first_onset(const float* x, int n, float thr)
{
    int i;
    for (i = 0; i < n; ++i)
        if (fabsf(x[i]) > thr)
            return i;
    return -1;
}

static int impulse_latency(double f0, float factor, int windowMs)
{
    PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, windowMs);
    float* out = (float*)calloc(PL_N, sizeof(float));
    float inbuf[PL_BLOCK];
    const float* pin[1];
    float* pout[1];
    int pos, i, onset = -1;

    if (p == NULL || out == NULL) { free(out); pl_psync_destroy(&p); return -1; }
    pl_psync_set_factor(p, factor);
    pl_psync_set_period(p, (float)(PL_SR / f0));

    for (pos = 0; pos < PL_N; pos += PL_BLOCK) {
        int len = (PL_BLOCK < PL_N - pos) ? PL_BLOCK : (PL_N - pos);
        for (i = 0; i < len; ++i)
            inbuf[i] = ((pos + i) == 0) ? 1.0f : 0.0f;
        pin[0] = inbuf;
        pout[0] = out + pos;
        pl_psync_process(p, pin, pout, 1, len);
    }
    onset = first_onset(out, PL_N, 1.0e-3f);
    pl_psync_destroy(&p);
    free(out);
    return onset;
}

/* Rendert einen Ton, dessen Frequenz linear von fStart nach fEnd gleitet
 * (fStart == fEnd: gehaltener Ton). Bei genuegend grossem Bereich durchlaeuft
 * er eine FFT-Groessenschwelle. xfadeOn/hystOn schalten den klickfreien
 * Crossfade bzw. die Hysterese ab (A/B-Nachweis). Rueckgabe: Anzahl der
 * Wechsel der benutzten FFT-Groesse (aus pl_psync_fft_size je Block). */
static int render_glide(const float* in, double fStart, double fEnd,
                        double durSec, double factor, int xfadeOn,
                        float* out, int* swInOut)
{
    PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, 40);
    const float* pin[1];
    float* pout[1];
    const int n = (int)(durSec * PL_SR);
    int pos, sw = 0, lastN = -1;

    if (swInOut != NULL)
        *swInOut = -1;
    if (p == NULL)
        return -1;
    pl_psync_set_factor(p, (float)factor);
    pl_psync_set_crossfade_enabled(p, xfadeOn);
    pl_psync_set_hysteresis_enabled(p, 0);   /* Alt-Verhalten: keine Hysterese */

    for (pos = 0; pos < n; pos += PL_BLOCK) {
        const int len = (PL_BLOCK < n - pos) ? PL_BLOCK : (n - pos);
        double frac = (durSec > 0.0) ? ((double)pos / PL_SR) / durSec : 1.0;
        double fr;
        int curN;
        if (frac > 1.0) frac = 1.0;
        fr = fStart + (fEnd - fStart) * frac;
        pl_psync_set_period(p, (float)(PL_SR / fr));
        pin[0] = in + pos; pout[0] = out + pos;
        pl_psync_process(p, pin, pout, 1, len);
        curN = pl_psync_fft_size(p);
        if (lastN >= 0 && curN != lastN) {
            ++sw;
            if (swInOut != NULL && *swInOut < 0)
                *swInOut = pos;   /* Eingangsindex des Wechsels */
        }
        lastN = curN;
    }
    pl_psync_destroy(&p);
    return sw;
}

/* Ton mit sinusfoermiger Periodenmodulation (Vibrato) um centerHz. depth ist
 * die relative Periodenschwankung (0.05 = +-5 %, 0.10 = +-10 %). Rueckgabe:
 * Anzahl der Wechsel der FFT-Groesse. */
static int render_vibrato(double centerHz, double depth, double rateHz,
                          double durSec, int xfadeOn, int hystOn, float* out)
{
    PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, 40);
    float inbuf[PL_BLOCK];
    const float* pin[1];
    float* pout[1];
    const int n = (int)(durSec * PL_SR);
    int pos, sw = 0, lastN = -1;
    double ph = 0.0;

    if (p == NULL)
        return -1;
    pl_psync_set_factor(p, 1.0f);
    pl_psync_set_crossfade_enabled(p, xfadeOn);
    pl_psync_set_hysteresis_enabled(p, hystOn);

    for (pos = 0; pos < n; pos += PL_BLOCK) {
        const int len = (PL_BLOCK < n - pos) ? PL_BLOCK : (n - pos);
        const double t0 = (double)pos / PL_SR;
        const double fr0 = centerHz * (1.0 + depth * sin(2.0 * M_PI * rateHz * t0));
        int i, curN;
        pl_psync_set_period(p, (float)(PL_SR / fr0));
        for (i = 0; i < len; ++i) {
            const double tt = (double)(pos + i) / PL_SR;
            const double fr = centerHz
                            * (1.0 + depth * sin(2.0 * M_PI * rateHz * tt));
            ph += fr / PL_SR;
            inbuf[i] = 0.3f * (float)sin(2.0 * M_PI * ph);
        }
        pin[0] = inbuf; pout[0] = out + pos;
        pl_psync_process(p, pin, pout, 1, len);
        curN = pl_psync_fft_size(p);
        if (lastN >= 0 && curN != lastN) ++sw;
        lastN = curN;
    }
    pl_psync_destroy(&p);
    return sw;
}

int main(void)
{
    float* out = (float*)calloc(PL_N, sizeof(float));
    double f;
    int i;

    if (out == NULL) { printf("calloc failed\n"); return 1; }
    printf("psync: Start\n");

    /* P1: Grundfunktion (Tonhoehe). */
    render_sine(220.0, 2.0f, 40, out, PL_N);
    f = estimate_freq(out + 40000, 40000, PL_SR);
    printf("  P1 220Hz x2 -> %.1f Hz\n", f);
    CHECK(fabs(f - 440.0) < 440.0 * 0.02);

    render_sine(220.0, 1.0f, 40, out, PL_N);
    f = estimate_freq(out + 40000, 40000, PL_SR);
    printf("  P1 220Hz x1 -> %.1f Hz\n", f);
    CHECK(fabs(f - 220.0) < 220.0 * 0.02);

    /* P2: Stetigkeit + keine Allokation im Audio-Pfad. */
    {
        PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, 40);
        float inbuf[PL_BLOCK];
        const float* pin[1];
        float* pout[1];
        int pos, ok = 1;

        for (i = 0; i < PL_N; ++i)
            out[i] = (float)sin(2.0 * M_PI * 300.0 * (double)i / PL_SR);
        pl_psync_set_factor(p, 1.5f);
        pl_psync_set_period(p, (float)(PL_SR / 300.0));

        pl_rt_guard_reset();
        pl_rt_guard_enter("psync process");
        for (pos = 0; pos < PL_N; pos += PL_BLOCK) {
            int len = (PL_BLOCK < PL_N - pos) ? PL_BLOCK : (PL_N - pos);
            for (i = 0; i < len; ++i) inbuf[i] = out[pos + i];
            pin[0] = inbuf; pout[0] = out + pos;
            pl_psync_process(p, pin, pout, 1, len);
        }
        pl_rt_guard_exit();
        pl_psync_destroy(&p);

        ok = all_finite(out, PL_N);
        printf("  P2 finite=%d alloc violations=%d (mechanism=%d)\n",
               ok, pl_rt_guard_violation_count(),
               pl_rt_guard_mechanism_available());
        CHECK(ok);
        if (pl_rt_guard_mechanism_available())
            CHECK(pl_rt_guard_violation_count() == 0);
    }

    /* P3: gemeldete und gemessene Latenz, konstant ueber die Tonhoehe. */
    {
        int reported = pl_psync_nominal_latency(40, PL_SR);
        int o130 = impulse_latency(130.0, 1.0f, 40);
        int o440 = impulse_latency(440.0, 1.0f, 40);
        printf("  P3 reported=%d onset130=%d onset440=%d\n",
               reported, o130, o440);
        CHECK(reported > 0);
        CHECK(o130 == reported);
        CHECK(o440 == reported);
        CHECK(o130 == o440);   /* das ist die Kernaussage: gleiche Latenz */
    }

    /* P4: Fensterbegrenzung wirkt (hohe Obergrenze erlaubt laengeres Fenster). */
    {
        PL_Psync* a = pl_psync_create(1, PL_SR, PL_BLOCK, 5);
        PL_Psync* b = pl_psync_create(1, PL_SR, PL_BLOCK, 100);
        float inbuf[PL_BLOCK];
        const float* pin[1];
        float* pout[1];
        float tmp[PL_BLOCK];
        int j;

        for (j = 0; j < PL_BLOCK; ++j) inbuf[j] = 0.1f;
        pin[0] = inbuf; pout[0] = tmp;
        pl_psync_set_period(a, (float)(PL_SR / 80.0));
        pl_psync_set_period(b, (float)(PL_SR / 80.0));
        pl_psync_process(a, pin, pout, 1, PL_BLOCK);
        pl_psync_process(b, pin, pout, 1, PL_BLOCK);
        printf("  P4 window 5ms=%d  100ms=%d\n",
               pl_psync_window_samples(a), pl_psync_window_samples(b));
        CHECK(pl_psync_window_samples(a) > 0);
        CHECK(pl_psync_window_samples(a) < pl_psync_window_samples(b));
        pl_psync_destroy(&a);
        pl_psync_destroy(&b);
    }

    /* P5: Stille bleibt sauber. */
    {
        PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, 40);
        float inbuf[PL_BLOCK];
        const float* pin[1];
        float* pout[1];
        float tmp[PL_BLOCK];
        int pos, j, ok = 1;

        for (j = 0; j < PL_BLOCK; ++j) inbuf[j] = 0.0f;
        pl_psync_set_factor(p, 2.0f);
        pl_psync_set_period(p, 0.0f);   /* unvoiced */
        pin[0] = inbuf; pout[0] = tmp;
        for (pos = 0; pos < PL_N; pos += PL_BLOCK) {
            pl_psync_process(p, pin, pout, 1, PL_BLOCK);
            for (j = 0; j < PL_BLOCK; ++j)
                if (!(isfinite(tmp[j])) || fabsf(tmp[j]) > 1.0e-6f) ok = 0;
        }
        printf("  P5 silence clean=%d\n", ok);
        CHECK(ok);
        pl_psync_destroy(&p);
    }

    /* P6: Integration ueber die Poly-Engine - der dritte Motor ist WIRKLICH
     * hoerbar (nicht nur der Direktpfad). Faktor 2 per Note 81 bei A4=440,
     * dryWet = 0 % (reiner Wet-Pfad), gemessene Tonhoehe ~440 Hz bei 220 Hz
     * Eingang. Damit ist belegt: Motor-Auswahl, Voice-Aufbau, Verarbeitung und
     * Latenz-Ausgleich greifen zusammen. */
    {
        PL_PolyEngine* eng = pl_poly_engine_create();
        float* in = (float*)calloc(PL_N, sizeof(float));
        float* po = (float*)calloc(PL_N, sizeof(float));
        const float* pin[1];
        float* pout[1];
        int pos, j;

        pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_PSYNC);
        pl_poly_engine_set_psync_window_ms(eng, 40);
        pl_poly_engine_prepare(eng, PL_SR, 1, PL_BLOCK);
        pl_poly_engine_set_dry_wet(eng, 1.0f);   /* 100 % Wet: reiner Motor */
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_a4(eng, 440.0f);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_note_on(eng, 81, 100);   /* +12 HT -> Faktor 2 */

        for (j = 0; j < PL_N; ++j)
            in[j] = 0.3f * (float)sin(2.0 * M_PI * 220.0 * (double)j / PL_SR);

        for (pos = 0; pos < PL_N; pos += PL_BLOCK) {
            int len = (PL_BLOCK < PL_N - pos) ? PL_BLOCK : (PL_N - pos);
            pin[0] = in + pos;
            pout[0] = po + pos;
            pl_poly_engine_process(eng, pin, pout, 1, len);
        }
        f = estimate_freq(po + 50000, 30000, PL_SR);
        printf("  P6 poly motor=PSYNC 220Hz -> %.1f Hz (want ~440)\n", f);
        CHECK(fabs(f - 440.0) < 440.0 * 0.05);
        pl_poly_engine_destroy(&eng);
        free(in);
        free(po);
    }

    /* P7/P8: WP-71 Formantkette wirkt (Formantlage) und formantMode schaltet
     * sie. Signal: Harmonische von 137 Hz mit Berg bei 1040 Hz, +7 HT.
     * Band-Ratio (Formantband gegen Hoehenband) wie im PSOLA-Formanttest. */
    {
        float* fin = (float*)calloc(PL_N, sizeof(float));
        double rDry, rIgnore, rPreserve, rmsI, rmsP;
        if (fin == NULL) { printf("calloc failed\n"); free(out); return 1; }
        psy_make_voice137(fin, PL_N);
        rDry = psy_formant_ratio(fin, (int)PL_SR, 8192);

        rmsI = psy_render_poly(fin, out, PL_N, PL_VOICE_MOTOR_PSYNC, 0, -1,
                               PSY_FORMANT_F0, 69 + 7, 0);
        rIgnore = psy_formant_ratio(out, (int)PL_SR, 8192);

        rmsP = psy_render_poly(fin, out, PL_N, PL_VOICE_MOTOR_PSYNC, 1, -1,
                               PSY_FORMANT_F0, 69 + 7, 0);
        rPreserve = psy_formant_ratio(out, (int)PL_SR, 8192);

        printf("  P7 Formant-Ratio: trocken %+.1f, aus %+.1f, an %+.1f dB\n",
               rDry, rIgnore, rPreserve);
        CHECK(all_finite(out, PL_N));
        CHECK(rIgnore < 2.0);              /* ohne Stufe wandert der Berg weg */
        CHECK(rPreserve > 3.0);            /* mit Kette steht er im Band     */
        CHECK(rPreserve > rIgnore + 6.0);  /* Kette wirkt deutlich           */

        printf("  P8 formantMode schaltet: aus %+.1f -> an %+.1f dB, Pegel an/aus=%.2f\n",
               rIgnore, rPreserve, (rmsI > 1e-9) ? rmsP / rmsI : 0.0);
        CHECK(rmsP > 1.0e-5);
        free(fin);
    }

    /* P9: Umschalten IGNORE -> PRESERVE mitten im Lauf klickt nicht und reisst
     * kein Loch. Schwellen unveraendert wie im PSOLA-Test (3x, -5 dB, 6 dB). */
    {
        float* sin3 = (float*)calloc(PSY_N3, sizeof(float));
        float* sout = (float*)calloc(PSY_N3, sizeof(float));
        const int swAt = (int)(PL_SR * 1.5);
        const int win  = (int)(PL_SR / 100);
        double preDb, postDb, stSet, stSw, ratio, dip, delta;
        int p;

        if (sin3 == NULL || sout == NULL) {
            printf("calloc failed\n");
            free(sin3); free(sout); free(out); return 1;
        }
        psy_make_saw110(sin3, PSY_N3);
        psy_render_poly(sin3, sout, PSY_N3, PL_VOICE_MOTOR_PSYNC, 0, swAt,
                        110.0, 69 + 7, 0);

        preDb  = psy_db(psy_rms_range(sout, swAt - (int)PL_SR, swAt - 480));
        postDb = psy_db(psy_rms_range(sout, PSY_N3 - (int)PL_SR / 2, PSY_N3));
        stSet  = psy_max_step(sout, PSY_N3 - (int)PL_SR / 2, PSY_N3);
        stSw   = psy_max_step(sout, swAt, swAt + 350 * (int)PL_SR / 1000);
        ratio  = (stSet > 1.0e-9) ? stSw / stSet : 0.0;
        dip    = 1.0e9;
        for (p = swAt; p + win <= swAt + 500 * (int)PL_SR / 1000; p += win) {
            const double d = psy_db(psy_rms_range(sout, p, p + win)) - preDb;
            if (d < dip)
                dip = d;
        }
        delta = postDb - preDb;
        printf("  P9 Umschalten: Klick %.2fx, Loch %+.2f dB, Pegel %+.2f dB\n",
               ratio, dip, delta);
        CHECK(all_finite(sout, PSY_N3));
        CHECK(stSet > 1.0e-9);
        CHECK(ratio <= 3.0);
        CHECK(dip >= -5.0);
        CHECK(fabs(delta) <= 6.0);
        free(sin3);
        free(sout);
    }

    /* P10: Latenz. Direktpfad bei vier Tonhoehen exakt gleich der gemeldeten
     * Motor-Latenz; die Formantkette fuegt KEINE eigene Verzoegerung hinzu
     * (Engine-Impuls Formant aus == an). */
    {
        const double lf[4] = { 130.0, 440.0, 1000.0, 2000.0 };
        const int reported = pl_psync_nominal_latency(40, PL_SR);
        int k, eA, eB;
        printf("  P10 Latenz gemeldet=%d\n", reported);
        for (k = 0; k < 4; ++k) {
            const int o = impulse_latency(lf[k], 1.0f, 40);
            printf("      f0=%6.0f: gemessen=%d\n", lf[k], o);
            CHECK(o == reported);
        }
        eA = psy_impulse_engine(440.0, 0);
        eB = psy_impulse_engine(440.0, 1);
        printf("      Engine 440Hz: Formant aus=%d an=%d\n", eA, eB);
        CHECK(eA == eB);
    }

    /* P11: Stabilitaet: keine Allokation im Audio-Pfad, keine NaN/Inf im
     * eingeschwungenen PRESERVE. */
    {
        float* fin = (float*)calloc(PL_N, sizeof(float));
        if (fin == NULL) { printf("calloc failed\n"); free(out); return 1; }
        psy_make_voice137(fin, PL_N);
        psy_render_poly(fin, out, PL_N, PL_VOICE_MOTOR_PSYNC, 1, -1,
                        PSY_FORMANT_F0, 69 + 7, 1);
        printf("  P11 finite=%d alloc violations=%d (mechanism=%d)\n",
               all_finite(out, PL_N), pl_rt_guard_violation_count(),
               pl_rt_guard_mechanism_available());
        CHECK(all_finite(out, PL_N));
        if (pl_rt_guard_mechanism_available())
            CHECK(pl_rt_guard_violation_count() == 0);
        free(fin);
    }

    /* P12: Klickfreier Groessenwechsel. Obertonreiches Signal (Stimme, 137 Hz)
     * mit Faktor 2, die Fensterperiode gleitet 240 -> 320 Hz. Damit faellt die
     * FFT-Groesse von 1024 auf 512 (Wechsel nach UNTEN) - genau die Richtung,
     * in der der Alt-Code beim Phasen-Reset einen lauten Knacks erzeugt.
     * Gemessen wird der groesste Einzel-Sample-Sprung im Fenster UM den Wechsel
     * (Ausgabe = Eingangswechsel + Latenz), bezogen auf einen ruhigen Abschnitt
     * nach dem Wechsel. */
    {
        const double dur = 3.0;
        const int n = (int)(dur * PL_SR);
        const int delay = pl_psync_nominal_latency(40, PL_SR);
        const int halfWin = 1500;     /* ~31 ms um den Wechsel          */
        const int farA = (int)(2.2 * PL_SR), farB = farA + 2000;
        float* fin  = (float*)calloc(n, sizeof(float));
        float* gNew = (float*)calloc(n, sizeof(float));
        float* gOld = (float*)calloc(n, sizeof(float));
        int swNew, swOld, swPosNew = -1, swPosOld = -1;
        int swOutNew, swOutOld;
        double locNew, farNew, locOld, farOld, rNew, rOld;

        if (fin == NULL || gNew == NULL || gOld == NULL) {
            printf("calloc failed\n");
            free(fin); free(gNew); free(gOld); free(out); return 1;
        }
        psy_make_voice137(fin, n);
        swNew = render_glide(fin, 240.0, 320.0, dur, 2.0, 1, gNew, &swPosNew);
        swOld = render_glide(fin, 240.0, 320.0, dur, 2.0, 0, gOld, &swPosOld);

        /* Ausgabezeitpunkt des Wechsels: Eingangsposition + feste Latenz. */
        swOutNew = swPosNew + delay;
        swOutOld = swPosOld + delay;
        locNew = psy_max_step(gNew, swOutNew - halfWin, swOutNew + halfWin);
        locOld = psy_max_step(gOld, swOutOld - halfWin, swOutOld + halfWin);
        farNew = psy_max_step(gNew, farA, farB);
        farOld = psy_max_step(gOld, farA, farB);
        rNew = (farNew > 1.0e-12) ? locNew / farNew : 0.0;
        rOld = (farOld > 1.0e-12) ? locOld / farOld : 0.0;
        printf("  P12 Wechsel: lokaler Sprung neu %.2fx, alt %.2fx "
               "(Wechsel neu=%d alt=%d)\n", rNew, rOld, swNew, swOld);
        CHECK(swNew >= 1);
        CHECK(swOld >= 1);
        CHECK(swPosNew > 0);
        CHECK(all_finite(gNew, n));
        CHECK(all_finite(gOld, n));
        CHECK(rOld > 10.0);   /* Alt: lauter Knacks (Sprung weit ueber Nutzsignal) */
        CHECK(rNew <= 2.5);   /* Neu: kein ausreissender Sprung                   */
        CHECK(rNew < rOld);   /* Neu klar besser als Alt                          */
        free(fin); free(gNew); free(gOld);
    }

    /* P13: Hysterese. Vibrato um die Schwelle L=512 (+-5 %, +-10 %). Mit
     * asymmetrischer Hysterese bleibt die einmal gewaehlte Groesse stehen;
     * ohne Hysterese flattert sie bei jeder Periode. */
    {
        const double dur = 3.0;
        const int n = (int)(dur * PL_SR);
        float* v = (float*)calloc(n, sizeof(float));
        int h5, o5, h10, o10;
        if (v == NULL) { printf("calloc failed\n"); free(out); return 1; }

        h5  = render_vibrato(281.25, 0.05, 5.0, dur, 1, 1, v);
        o5  = render_vibrato(281.25, 0.05, 5.0, dur, 1, 0, v);
        h10 = render_vibrato(281.25, 0.10, 5.0, dur, 1, 1, v);
        o10 = render_vibrato(281.25, 0.10, 5.0, dur, 1, 0, v);
        printf("  P13 Vibrato Umschaltungen: +-5%% Hysterese=%d ohne=%d | "
               "+-10%% Hysterese=%d ohne=%d\n", h5, o5, h10, o10);
        CHECK(h5  <= 2);
        CHECK(h10 <= 2);
        CHECK(o5  >= 4);
        CHECK(o10 >= 4);
        CHECK(h5 <= o5);
        CHECK(h10 <= o10);
        free(v);
    }

    /* P14: Bidirektionales Formant-Umschalten IGNORE -> PRESERVE -> IGNORE
     * im PSYNC-Motor: Direktpfad wird im eingeschwungenen PRESERVE pausiert,
     * waermt beim Rueckwechsel auf IGNORE klick- und lochfrei vor (<= 3x,
     * >= -5 dB), 0 Allokationen. */
    {
        const int n5 = 5 * (int)PL_SR;
        const int swOn = (int)(1.0 * PL_SR);
        const int swOff = (int)(3.5 * PL_SR);
        const int win = (int)(PL_SR / 100);
        float* sin5 = (float*)calloc((size_t)n5, sizeof(float));
        float* sout5 = (float*)calloc((size_t)n5, sizeof(float));
        PL_PolyEngine* eng = pl_poly_engine_create();
        const float* pin[1];
        float* pout[1];
        int pos, p, state = 0;
        int directIdleInPreserve = -1;
        int directActiveAfterIgnore = -1;
        double preDb, refDb, stSet, stSwOff, ratioOff, dipOff;

        if (!sin5 || !sout5 || !eng) {
            printf("calloc failed\n");
            free(sin5); free(sout5); pl_poly_engine_destroy(&eng);
            free(out); return 1;
        }
        psy_make_voice137(sin5, n5);

        pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_PSYNC);
        pl_poly_engine_set_psync_window_ms(eng, 40);
        pl_poly_engine_prepare(eng, PL_SR, 1, PL_BLOCK);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_a4(eng, 440.0f);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_formant_mode(eng, 0);
        pl_poly_engine_note_on(eng, 69 + 7, 100);
        pl_poly_engine_set_detected_f0(eng, (float)PSY_FORMANT_F0, 1);

        pl_rt_guard_reset();
        for (pos = 0; pos < n5; pos += PL_BLOCK) {
            const int len = (PL_BLOCK < n5 - pos) ? PL_BLOCK : (n5 - pos);
            if (state == 0 && pos >= swOn) {
                pl_poly_engine_set_formant_mode(eng, 1);
                state = 1;
            } else if (state == 1 && pos >= swOff) {
                directIdleInPreserve = pl_poly_engine_voice_direct_active(eng, 0);
                pl_poly_engine_set_formant_mode(eng, 0);
                state = 2;
            }
            pin[0] = sin5 + pos;
            pout[0] = sout5 + pos;
            pl_rt_guard_enter("psync bidirectional switch");
            pl_poly_engine_process(eng, pin, pout, 1, len);
            pl_rt_guard_exit();
            pl_poly_engine_set_detected_f0(eng, (float)PSY_FORMANT_F0, 1);
        }
        directActiveAfterIgnore = pl_poly_engine_voice_direct_active(eng, 0);
        pl_poly_engine_destroy(&eng);

        preDb = psy_db(psy_rms_range(sout5, swOff - (int)(0.5 * PL_SR), swOff - 480));
        refDb = psy_db(psy_rms_range(sout5, n5 - (int)(0.5 * PL_SR), n5));
        /* Referenzpegel fuer das Loch: Minimum aus Vor- und Zielpegel (da
         * PRESERVE auf saw110 +5.6 dB lauter ist als IGNORE). */
        if (refDb < preDb)
            preDb = refDb;
        stSet = psy_max_step(sout5, n5 - (int)(0.5 * PL_SR), n5);
        stSwOff = psy_max_step(sout5, swOff, swOff + 350 * (int)PL_SR / 1000);
        ratioOff = (stSet > 1.0e-9) ? stSwOff / stSet : 0.0;
        dipOff = 1.0e9;
        for (p = swOff; p + win <= swOff + 500 * (int)PL_SR / 1000; p += win) {
            const double d = psy_db(psy_rms_range(sout5, p, p + win)) - preDb;
            if (d < dipOff)
                dipOff = d;
        }
        printf("  P14 Bidirektional PRESERVE->IGNORE: directPreserve=%d "
               "directIgnore=%d Klick %.2fx Loch %+.2f dB\n",
               directIdleInPreserve, directActiveAfterIgnore, ratioOff, dipOff);
        CHECK(all_finite(sout5, n5));
        CHECK(directIdleInPreserve == 0);
        CHECK(directActiveAfterIgnore == 1);
        CHECK(stSet > 1.0e-9);
        CHECK(ratioOff <= 3.0);
        CHECK(dipOff >= -5.0);
        if (pl_rt_guard_mechanism_available())
            CHECK(pl_rt_guard_violation_count() == 0);
        free(sin5);
        free(sout5);
    }

    /* P15 (Paket B.1): Tiefer E-Bass B0 (30.9 Hz) mit 1024->2048-Wechsel und
     * unvoiced-Pause dazwischen. Kein OLA-Blowup (peak < 1.0, maxJump < 0.25)
     * und kein Rueckfall auf 1024 waehrend der kurzen Pause (lastPeriod). */
    {
        const int nUnv1 = (int)(0.10 * PL_SR);
        const int nNote1 = (int)(0.30 * PL_SR);
        const int nPause = (int)(0.15 * PL_SR);
        const int nNote2 = (int)(0.25 * PL_SR);
        const int nTot = nUnv1 + nNote1 + nPause + nNote2;
        float* bin = (float*)calloc((size_t)nTot, sizeof(float));
        float* bout = (float*)calloc((size_t)nTot, sizeof(float));
        PL_Psync* ps = pl_psync_create(1, PL_SR, PL_BLOCK, 40);
        int pos, fftDuringPause = 0;
        float maxPeak = 0.0f, maxJump = 0.0f, prev = 0.0f;

        if (!bin || !bout || !ps) {
            printf("calloc/create failed\n");
            free(bin); free(bout); pl_psync_destroy(&ps);
            free(out); return 1;
        }
        for (pos = 0; pos < nTot; ++pos) {
            if ((pos >= nUnv1 && pos < nUnv1 + nNote1)
                || (pos >= nUnv1 + nNote1 + nPause)) {
                double t = (double)pos / PL_SR;
                double w = 2.0 * M_PI * 30.9 * t;
                bin[pos] = (float)(0.14 * (sin(w) + 0.8 * sin(2.0 * w) + 0.5 * sin(3.0 * w)));
            }
        }
        pl_psync_reset_factor(ps, 2.0f);
        pl_rt_guard_reset();
        for (pos = 0; pos < nTot; pos += PL_BLOCK) {
            const int len = (PL_BLOCK < nTot - pos) ? PL_BLOCK : (nTot - pos);
            const float* pin[1] = { bin + pos };
            float* pout[1] = { bout + pos };
            int inNote = (pos >= nUnv1 && pos < nUnv1 + nNote1)
                      || (pos >= nUnv1 + nNote1 + nPause);
            float per = inNote ? (float)(PL_SR / 30.9) : 0.0f;
            pl_rt_guard_enter("psync P15 B0 switch");
            pl_psync_set_period(ps, per);
            pl_psync_process(ps, pin, pout, 1, len);
            pl_rt_guard_exit();
            if (pos >= nUnv1 + nNote1 + PL_BLOCK
                && pos < nUnv1 + nNote1 + nPause) {
                fftDuringPause = pl_psync_fft_size(ps);
            }
        }
        for (pos = 0; pos < nTot; ++pos) {
            float av = fabsf(bout[pos]);
            float jp = fabsf(bout[pos] - prev);
            if (av > maxPeak) maxPeak = av;
            if (jp > maxJump) maxJump = jp;
            prev = bout[pos];
        }
        printf("  P15 B0 1024->2048 & Pause: peak=%.4f maxJump=%.4f pauseNfft=%d\n",
               maxPeak, maxJump, fftDuringPause);
        CHECK(all_finite(bout, nTot));
        CHECK(maxPeak < 1.0f);
        CHECK(maxJump < 0.25f);
        CHECK(fftDuringPause == 2048);
        if (pl_rt_guard_mechanism_available())
            CHECK(pl_rt_guard_violation_count() == 0);
        pl_psync_destroy(&ps);
        free(bin);
        free(bout);
    }

    free(out);

    if (g_fail == 0) {
        printf("psync: PASS\n");
        return 0;
    }
    printf("psync: FAIL (%d Befund(e))\n", g_fail);
    return 1;
}
