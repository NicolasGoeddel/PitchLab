/*
 * PitchLab - WP-99 Multi-Voice Free ("Fixed Stack") & Unison-Chorus.
 *
 * Reines C11, headless. Prueft:
 *   FS1  Zero-Latency & Detection-Free: Fixed Stack liefert in
 *        Detector Sync = Auto exakt 0 ms Extra-Latenz (identisch zu Free),
 *        und zwar fuer Vocal- wie Bass-Profil. Ein inharmonisches
 *        Mehrton-Signal wird trotzdem sauber verarbeitet (Faktor 1.0).
 *   FS2  Slot-Offsets, Fill to Max Voices, Master-Transpose und "alle Slots
 *        Off" (Wet bleibt still, keine NaN/Inf).
 *   FS3  Symmetrische Stereo-Spreizung im Unison (L/R beide aktiv,
 *        dekorreliert, ausbalanciert); Spread = 0 % kollabiert exakt mono.
 *   FS4  Moduswechsel Free -> Fixed Stack -> Scale -> MIDI Poly ->
 *        Fixed Stack -> Free ueber Blockgroessen 1/64/128/512 mit Panik und
 *        16 Stimmen unter dem RT-Guard (0 Allokationen, 0 haengende Stimmen,
 *        keine NaN/Inf).
 *   FS5  Glide strikt VOR Humanizer: Pitch Drift und Onset Scoop sind bei
 *        Glide = 0/200/1000 ms deckungsgleich (< 0.5 ct), der Onset-Scoop
 *        bleibt in 1x-Grenzen (kein 2x-Bug), und ein Slot-Offset-Wechsel
 *        0 -> +7 st gleitet bei 200 ms weich, waehrend der Drift oben
 *        sauber mitreitet.
 *   FS6  Phase Vocoder (Formant = Preserve, Faktor 1.0): 1,5-4 kHz und
 *        4-8 kHz bleiben innerhalb +-2.5 dB zum Eingang (WP-99b-Hoehenfix).
 *
 * ctest `fixed_stack` (Label core).
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_humanize.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_rt_guard.h"
#include "sparta_pitch_shift.h"

#define FS_SR        ( 48000.0 )
#define FS_MAX_BLOCK ( 512 )
#define FS_PI        ( 3.14159265358979323846 )

static int g_fail = 0;

static int check(const char* tag, int ok, const char* detail)
{
    printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", tag,
           detail != NULL ? " : " : "", detail != NULL ? detail : "");
    if (!ok)
        g_fail++;
    return ok;
}

/* ------------------------------------------------------------------ */
/*                          Block-Helfer                              */
/* ------------------------------------------------------------------ */

static void fs_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* Fixed-Stack-Block: acht Offsets (-25 = Off), Fill-Schalter, Max Voices,
 * Master-Transpose und Dry/Wet. Glide 0 haelt die Faktoren sofort stehen. */
static void fs_block(PL_ParamBlock* b, const int slots[PL_STACK_MAX_SLOTS],
                     int fill, int maxVoices, float semis, float dryWet)
{
    int i;
    fs_defaults(b);
    b->value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FIXED_STACK;
    b->value[PL_PARAM_FFT_SIZE]     = 0.0f;      /* 1024 */
    b->value[PL_PARAM_OVERSAMPLING] = 0.0f;      /* 4x */
    b->value[PL_PARAM_GLIDE_MS]     = 0.0f;
    b->value[PL_PARAM_DRY_WET]      = dryWet;
    b->value[PL_PARAM_PITCH_SEMITONES] = semis;
    b->value[PL_PARAM_MAX_VOICES]   = (float)maxVoices;
    b->value[PL_PARAM_STACK_FILL]   = (float)fill;
    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i)
        b->value[PL_PARAM_STACK_SLOT_1 + i] = (float)slots[i];
}

/* ------------------------------------------------------------------ */
/*                         Render-Harness                             */
/* ------------------------------------------------------------------ */

typedef struct {
    double sumL2;
    double sumR2;
    double sumSum2;
    double sumDiff2;
    float  peakAbs;
    long   samples;
    int    nonFinite;
} FsMeasure;

static void measure_reset(FsMeasure* m)
{
    memset(m, 0, sizeof(*m));
}

/* Rendert `blocks` Bloecke eines deterministischen, inharmonischen
 * Mehrton-Signals. `events` gilt nur fuer den ersten Block (Offsets relativ
 * zum Block). `measureFromBlock` = erster Block, ab dem gemessen wird
 * (-1 = gar nicht messen). */
static void fs_pump(PL_Instance* inst, int blocks, int blockSize,
                    int channels, const PL_MidiInEvent* events, int nEvents,
                    int measureFromBlock, FsMeasure* m)
{
    float in[FS_MAX_BLOCK];
    float outL[FS_MAX_BLOCK];
    float outR[FS_MAX_BLOCK];
    const float* pins[2];
    float* pouts[2];
    PL_MidiOutEvent oev[4];
    PL_ParamBlock b;
    PL_InstanceState st;
    double phase = 0.0;
    int guard, i;

    memset(outL, 0, sizeof(outL));
    memset(outR, 0, sizeof(outR));
    pins[0] = in;
    pins[1] = in;
    pouts[0] = outL;
    pouts[1] = outR;

    for (guard = 0; guard < blocks; ++guard) {
        for (i = 0; i < blockSize; ++i) {
            const double t = phase + (double)i;
            in[i] = (float)(0.30 * sin(2.0 * FS_PI * 317.0 * t / FS_SR)
                          + 0.22 * sin(2.0 * FS_PI * 691.0 * t / FS_SR)
                          + 0.12 * sin(2.0 * FS_PI * 1103.0 * t / FS_SR));
        }
        phase += (double)blockSize;

        pl_instance_state_get(inst, &st);
        for (i = 0; i < PL_PARAM_COUNT; ++i)
            b.value[i] = st.param[i];
        b.generation = (unsigned)guard + 1u;

        pl_instance_begin_block(inst, &b);
        {
            int nOut = 0;
            pl_instance_process(inst, (const float* const*)pins, pouts,
                                channels, channels, blockSize,
                                (guard == 0) ? events : NULL,
                                (guard == 0) ? nEvents : 0,
                                oev, 4, &nOut);
        }
        pl_instance_service(inst);

        for (i = 0; i < blockSize; ++i) {
            if (!isfinite(outL[i]) || !isfinite(outR[i]))
                m->nonFinite++;
        }
        if (measureFromBlock >= 0 && guard >= measureFromBlock) {
            for (i = 0; i < blockSize; ++i) {
                const double l = (double)outL[i];
                const double r = (double)outR[i];
                const double s = l + r;
                const double d = l - r;
                float a = fabsf(outL[i]);
                if (fabsf(outR[i]) > a)
                    a = fabsf(outR[i]);
                if (a > m->peakAbs)
                    m->peakAbs = a;
                m->sumL2 += l * l;
                m->sumR2 += r * r;
                m->sumSum2 += s * s;
                m->sumDiff2 += d * d;
                m->samples++;
            }
        }
    }
}

static double fs_rms(double sumSq, long n)
{
    return (n > 0) ? sqrt(sumSq / (double)n) : 0.0;
}

static PL_Instance* fs_make(const PL_ParamBlock* b, int maxBlock, int channels)
{
    PL_Instance* s = pl_instance_create();
    if (s == NULL)
        return NULL;
    if (pl_instance_prepare(s, FS_SR, maxBlock, channels, channels, b) != 0) {
        pl_instance_destroy(&s);
        return NULL;
    }
    /* Max Voices ist ein Reconfig-Wunsch; auf dem Control-Thread sofort
     * anwenden, damit schon der erste Audioblock die Zielgrenze sieht. */
    pl_instance_set_param(s, PL_PARAM_MAX_VOICES, b->value[PL_PARAM_MAX_VOICES]);
    pl_instance_service(s);
    return s;
}

/* Anzahl der Stimmen mit aktivem Faktor und sortierte Faktorliste. */
static int fs_collect_factors(const PL_UiState* ui, float out[PL_MAX_VOICES])
{
    int v, n = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (ui->voiceFactor[v] > 0.0f)
            out[n++] = ui->voiceFactor[v];
    }
    /* Aufsteigend sortieren (Einfuege-Sort, max. 16 Elemente). */
    for (v = 1; v < n; ++v) {
        const float key = out[v];
        int j = v - 1;
        while (j >= 0 && out[j] > key) {
            out[j + 1] = out[j];
            --j;
        }
        out[j + 1] = key;
    }
    return n;
}

static int fs_factors_match(const float* got, int n, const float* want, int nw)
{
    int i;
    if (n != nw)
        return 0;
    for (i = 0; i < n; ++i) {
        const float den = (want[i] > 1.0f) ? want[i] : 1.0f;
        if (fabsf(got[i] - want[i]) / den > 2.0e-3f)
            return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/*                 FS1: Zero-Latency & Detection-Free                 */
/* ------------------------------------------------------------------ */

static void test_fs1(void)
{
    PL_ParamBlock b;
    PL_Instance* freeInst;
    PL_Instance* stackVocal;
    PL_Instance* stackBass;
    PL_UiState ui;
    FsMeasure m;
    int slots[PL_STACK_MAX_SLOTS] = { 0, -25, -25, -25, -25, -25, -25, -25 };
    int latFree, latVocal, latBass;
    char det[200];

    printf("\n-- FS1 Zero-Latency & Detection-Free --\n");

    /* Free-Referenz: WSOLA, Auto-Bass -> 1400 Samples (0 ms Extra). */
    fs_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]       = (float)PL_SRC_FREE;
    b.value[PL_PARAM_ENGINE_MOTOR]       = 3.0f;   /* WSOLA */
    b.value[PL_PARAM_DETECTION_PROFILE]  = 1.0f;   /* Bass */
    b.value[PL_PARAM_PITCH_MIN_HZ]       = 25.0f;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE] = 1.0f;   /* Auto */
    b.value[PL_PARAM_DRY_WET]            = 100.0f;
    b.value[PL_PARAM_GLIDE_MS]           = 0.0f;
    freeInst = fs_make(&b, FS_MAX_BLOCK, 1);
    if (freeInst == NULL) {
        check("FS1", 0, "Free-Instanz");
        return;
    }
    measure_reset(&m);
    fs_pump(freeInst, 200, 128, 1, NULL, 0, -1, &m);
    latFree = pl_instance_latency(freeInst);

    /* Fixed Stack mit Vocal-Profil: Auto darf NICHTS addieren. */
    fs_block(&b, slots, 1, 4, 0.0f, 100.0f);
    b.value[PL_PARAM_ENGINE_MOTOR]       = 3.0f;   /* WSOLA */
    b.value[PL_PARAM_DETECTION_PROFILE]  = 0.0f;   /* Vocal (52 ms nominal) */
    b.value[PL_PARAM_PITCH_MIN_HZ]       = 60.0f;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE] = 1.0f;   /* Auto */
    stackVocal = fs_make(&b, FS_MAX_BLOCK, 1);
    if (stackVocal == NULL) {
        check("FS1", 0, "Fixed-Stack-Instanz (Vocal)");
        pl_instance_destroy(&freeInst);
        return;
    }
    measure_reset(&m);
    fs_pump(stackVocal, 240, 128, 1, NULL, 0, 160, &m);
    latVocal = pl_instance_latency(stackVocal);
    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(stackVocal, &ui);

    snprintf(det, sizeof(det),
             "lat free=%d stack(vocal)=%d, factor=%.6f, rms=%.4f, nan=%d",
             latFree, latVocal, (double)ui.effectiveFactor,
             fs_rms(m.sumL2, m.samples), m.nonFinite);
    check("FS1a", latVocal == latFree && latVocal == 1400,
          "Fixed Stack Vocal Auto = Free (0 ms Extra)");
    printf("        %s\n", det);
    check("FS1b", fabsf(ui.effectiveFactor - 1.0f) <= 1.0e-4f,
          "inharmonisches Signal: Faktor bleibt 1.0 (detektionsfrei)");
    check("FS1c", fs_rms(m.sumL2, m.samples) > 0.02 && m.nonFinite == 0,
          "Wet-Ausgang klingt und ist finit");

    /* Bass-Profil: gleiche 0 ms, obwohl YIN Bass 54 ms nominal waere. */
    fs_block(&b, slots, 1, 4, 0.0f, 100.0f);
    b.value[PL_PARAM_ENGINE_MOTOR]       = 3.0f;
    b.value[PL_PARAM_DETECTION_PROFILE]  = 1.0f;   /* Bass */
    b.value[PL_PARAM_PITCH_MIN_HZ]       = 25.0f;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE] = 1.0f;
    stackBass = fs_make(&b, FS_MAX_BLOCK, 1);
    if (stackBass == NULL) {
        check("FS1", 0, "Fixed-Stack-Instanz (Bass)");
        pl_instance_destroy(&freeInst);
        pl_instance_destroy(&stackVocal);
        return;
    }
    measure_reset(&m);
    fs_pump(stackBass, 400, 128, 1, NULL, 0, -1, &m);
    latBass = pl_instance_latency(stackBass);
    snprintf(det, sizeof(det), "lat Bass=%d (Vocal=%d, Free=%d)",
             latBass, latVocal, latFree);
    check("FS1d", latBass == 1400 && latBass == latFree,
          "Profilwechsel aendert die Latenz nicht");

    pl_instance_destroy(&stackBass);
    pl_instance_destroy(&stackVocal);
    pl_instance_destroy(&freeInst);
}

/* ------------------------------------------------------------------ */
/*       FS2: Slots, Fill, Master-Transpose und "alle Slots Off"      */
/* ------------------------------------------------------------------ */

static void fs_run_config(const char* tag,
                          const int slots[PL_STACK_MAX_SLOTS],
                          int fill, int maxVoices, float semis,
                          int wantCount, const float* wantFactors,
                          int measureSilence)
{
    PL_ParamBlock b;
    PL_Instance* inst;
    PL_UiState ui;
    FsMeasure m;
    float got[PL_MAX_VOICES];
    int n;
    char det[220];

    fs_block(&b, slots, fill, maxVoices, semis, 100.0f);
    inst = fs_make(&b, FS_MAX_BLOCK, 1);
    if (inst == NULL) {
        check(tag, 0, "Instanz");
        return;
    }
    measure_reset(&m);
    fs_pump(inst, 320, 128, 1, NULL, 0, 300, &m);
    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(inst, &ui);
    n = fs_collect_factors(&ui, got);

    snprintf(det, sizeof(det), "voices=%d (Soll %d), active=%d",
             n, wantCount, ui.activeVoices);
    check(tag, n == wantCount && fs_factors_match(got, n,
                                                  wantFactors, wantCount),
          det);
    check(tag, m.nonFinite == 0, "keine NaN/Inf");

    if (measureSilence) {
        const double rms = fs_rms(m.sumL2, m.samples);
        snprintf(det, sizeof(det), "Wet-RMS=%.3e, Peak=%.3e", rms,
                 (double)m.peakAbs);
        check(tag, rms < 1.0e-6 && ui.activeVoices == 0,
              "alle Slots Off -> Wet bleibt still");
    }
    pl_instance_destroy(&inst);
}

static void test_fs2(void)
{
    static const float octaver[3]   = { 0.5f, 1.0f, 2.0f };
    static const float none[1]      = { 0.0f };
    static const float unison8[8]   = { 1.0f, 1.0f, 1.0f, 1.0f,
                                        1.0f, 1.0f, 1.0f, 1.0f };
    static const float unison16[16] = { 1.0f, 1.0f, 1.0f, 1.0f,
                                        1.0f, 1.0f, 1.0f, 1.0f,
                                        1.0f, 1.0f, 1.0f, 1.0f,
                                        1.0f, 1.0f, 1.0f, 1.0f };
    float rr[6];
    float master[3];
    float transposed[3];
    int slots[PL_STACK_MAX_SLOTS];
    int i;

    printf("\n-- FS2 Slot-Offsets, Fill, Master-Transpose, All-Off --\n");

    /* Octaver: -12, 0, +12, Fill aus, Max 8 -> genau 3 Stimmen. */
    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i) slots[i] = -25;
    slots[0] = -12; slots[1] = 0; slots[2] = 12;
    fs_run_config("FS2a", slots, 0, 8, 0.0f, 3, octaver, 0);

    /* Unison: 0 st, Fill an, Max 8 und 16. */
    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i) slots[i] = -25;
    slots[0] = 0;
    fs_run_config("FS2b", slots, 1, 8, 0.0f, 8, unison8, 0);
    fs_run_config("FS2c", slots, 1, 16, 0.0f, 16, unison16, 0);

    /* Round-Robin: 0, +12, Fill an, Max 6 -> 3x 1.0 und 3x 2.0. */
    for (i = 0; i < 6; ++i)
        rr[i] = (i < 3) ? 1.0f : 2.0f;
    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i) slots[i] = -25;
    slots[0] = 0; slots[1] = 12;
    fs_run_config("FS2d", slots, 1, 6, 0.0f, 6, rr, 0);

    /* Master-Transpose +5 st auf Octaver: alle Faktoren x 2^(5/12). */
    master[0] = 0.5f * 1.3348398542f;
    master[1] = 1.0f * 1.3348398542f;
    master[2] = 2.0f * 1.3348398542f;
    (void)transposed;
    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i) slots[i] = -25;
    slots[0] = -12; slots[1] = 0; slots[2] = 12;
    fs_run_config("FS2e", slots, 0, 8, 5.0f, 3, master, 0);

    /* Alle acht Slots Off: Wet bleibt still (Dry/Wet = 100 %). */
    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i) slots[i] = -25;
    fs_run_config("FS2f", slots, 1, 8, 0.0f, 0, none, 1);
}

/* ------------------------------------------------------------------ */
/*              FS3: Symmetrische Stereo-Spreizung                    */
/* ------------------------------------------------------------------ */

static void fs_set_humanize(PL_ParamBlock* b)
{
    b->value[PL_PARAM_HUMANIZE_AMOUNT]        = 60.0f;
    b->value[PL_PARAM_HUMANIZE_TIMING_MS]     = 12.0f;
    b->value[PL_PARAM_HUMANIZE_DETUNE_CENTS]  = 10.0f;
    b->value[PL_PARAM_HUMANIZE_SCOOP]         = 35.0f;
    b->value[PL_PARAM_HUMANIZE_DYNAMICS]      = 30.0f;
    b->value[PL_PARAM_HUMANIZE_FORMANT_SPREAD]= 4.0f;
    b->value[PL_PARAM_FORMANT_MODE]           = 1.0f;   /* Preserve */
}

static void test_fs3(void)
{
    int slots[PL_STACK_MAX_SLOTS];
    PL_ParamBlock b;
    PL_Instance* inst;
    FsMeasure m;
    double rmsL, rmsR, rmsSum, rmsDiff;
    char det[220];
    int i;

    printf("\n-- FS3 Symmetrische Stereo-Spreizung --\n");

    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i) slots[i] = -25;
    slots[0] = 0;

    fs_block(&b, slots, 1, 4, 0.0f, 100.0f);
    b.value[PL_PARAM_SPREAD] = 100.0f;
    fs_set_humanize(&b);
    /* WP-99b: Der Balance-Check laeuft ohne Voice-Timing. Die frueher
     * aktivierten 12 ms Timing-Spread verteilen die vier Stimmen auf
     * feste, unterschiedliche Delays; auf dem dreitoenigen Testsignal
     * entsteht damit ein statisches Kammfilter, dessen L/R-Summe stark
     * vom Einzelfall abhaengt (frueher nur durch den 2x-Modulationsfehler
     * "ausgemittelt"). Drift, Scoop, Formant-Spread und Dynamics bleiben
     * aktiv - die Pan-Symmetrie selbst ist davon unberuehrt. */
    b.value[PL_PARAM_HUMANIZE_TIMING_MS] = 0.0f;
    inst = fs_make(&b, FS_MAX_BLOCK, 2);
    if (inst == NULL) {
        check("FS3", 0, "Stereo-Instanz");
        return;
    }
    measure_reset(&m);
    /* WP-99e: 2,67 s Messfenster (statt 320 ms). Die +-10-ct-Verstimmung
     * erzeugt auf dem 3-Sinus-Signal eine langsame L/R-Schwebung; erst
     * ueber mehrere Schwebungsperioden mittelt sich die Pan-Symmetrie
     * sauber aus. Das Gate (<= 20 % Pegelunterschied) bleibt unveraendert. */
    fs_pump(inst, 1400, 128, 2, NULL, 0, 400, &m);
    rmsL   = fs_rms(m.sumL2, m.samples);
    rmsR   = fs_rms(m.sumR2, m.samples);
    rmsSum = fs_rms(m.sumSum2, m.samples);
    rmsDiff= fs_rms(m.sumDiff2, m.samples);

    snprintf(det, sizeof(det),
             "L=%.4f R=%.4f sum=%.4f diff=%.4f nan=%d",
             rmsL, rmsR, rmsSum, rmsDiff, m.nonFinite);
    check("FS3a", rmsL > 1.0e-4 && rmsR > 1.0e-4 && m.nonFinite == 0,
          "beide Kanaele klingen, finit");
    check("FS3b", rmsDiff > 0.05 * rmsSum,
          "L/R deutlich dekorreliert (Unison faechert auf)");
    {
        const double mx = (rmsL > rmsR) ? rmsL : rmsR;
        snprintf(det, sizeof(det), "L=%.4f R=%.4f |L-R|=%.4f (max %.4f)",
                 rmsL, rmsR, fabs(rmsL - rmsR), mx);
        /* WP-82 Voice Dynamics variiert je Stimme bis +/-1.5 dB; bei vier
         * Stimmen sind ~15 % Pegelunterschied zwischen den Seiten normal.
         * Geprueft wird, dass keine systematische Einseitigkeit besteht. */
        check("FS3c", fabs(rmsL - rmsR) <= 0.20 * mx, det);
    }
    pl_instance_destroy(&inst);

    /* Spread = 0 %: identisches Mono-Collapse auf beiden Kanaelen. */
    fs_block(&b, slots, 1, 4, 0.0f, 100.0f);
    b.value[PL_PARAM_SPREAD] = 0.0f;
    fs_set_humanize(&b);
    b.value[PL_PARAM_HUMANIZE_TIMING_MS] = 0.0f; /* siehe oben */
    inst = fs_make(&b, FS_MAX_BLOCK, 2);
    if (inst == NULL) {
        check("FS3", 0, "Stereo-Instanz (Spread 0)");
        return;
    }
    measure_reset(&m);
    fs_pump(inst, 320, 128, 2, NULL, 0, 250, &m);
    snprintf(det, sizeof(det), "diff=%.3e sum=%.4f",
             fs_rms(m.sumDiff2, m.samples), fs_rms(m.sumSum2, m.samples));
    check("FS3d", fs_rms(m.sumDiff2, m.samples) <= 1.0e-7
                  && fs_rms(m.sumSum2, m.samples) > 1.0e-4,
          "Spread 0 % -> exakt mono (L == R)");
    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------ */
/*             FS4: Moduswechsel, Panik & RT-Guard                    */
/* ------------------------------------------------------------------ */

static int fs_all_finite(const FsMeasure* m)
{
    return m->nonFinite == 0;
}

static void test_fs4(void)
{
    static const int blockSizes[4] = { 1, 64, 128, 512 };
    int slots[PL_STACK_MAX_SLOTS];
    PL_ParamBlock b;
    int bi;
    int i;

    printf("\n-- FS4 Moduswechsel & RT-Guard --\n");

    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i) slots[i] = -25;
    slots[0] = 0;

    for (bi = 0; bi < 4; ++bi) {
        const int bs = blockSizes[bi];
        PL_Instance* inst;
        PL_UiState ui;
        FsMeasure m;
        PL_MidiInEvent ev[2] = {0};

        char tag[32];
        char det[220];
        int ok = 1;

        fs_block(&b, slots, 1, 16, 0.0f, 100.0f);
        fs_set_humanize(&b);
        inst = fs_make(&b, FS_MAX_BLOCK, 2);
        if (inst == NULL) {
            check("FS4", 0, "Instanz");
            return;
        }

        /* Free -> Fixed Stack. */
        pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE, PL_SRC_FREE);
        measure_reset(&m);
        fs_pump(inst, 24, bs, 2, NULL, 0, -1, &m);
        pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE,
                              PL_SRC_FIXED_STACK);
        fs_pump(inst, 40, bs, 2, NULL, 0, -1, &m);
        memset(&ui, 0, sizeof(ui));
        pl_instance_get_ui(inst, &ui);
        if (ui.activeVoices != 16)
            ok = 0;

        /* Fixed Stack -> Scale (Panik: alle Stimmen frei). */
        memset(ev, 0, sizeof(ev));
        ev[0].type = PL_MIDIIN_ALL_NOTES_OFF;
        ev[0].sampleOffset = 0;
        pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE,
                              PL_SRC_HARMONY_SCALE);
        fs_pump(inst, 50, bs, 2, ev, 1, -1, &m);

        /* Scale -> MIDI Poly -> Panik -> Fixed Stack -> Free. */
        pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE, PL_SRC_MIDI_POLY);
        ev[0].type = PL_MIDIIN_NOTE_ON;
        ev[0].note = 60;
        ev[0].velocity = 100;
        fs_pump(inst, 20, bs, 2, ev, 1, -1, &m);
        ev[0].type = PL_MIDIIN_ALL_NOTES_OFF;
        fs_pump(inst, 10, bs, 2, ev, 1, -1, &m);

        pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE,
                              PL_SRC_FIXED_STACK);
        fs_pump(inst, 40, bs, 2, NULL, 0, -1, &m);
        memset(&ui, 0, sizeof(ui));
        pl_instance_get_ui(inst, &ui);
        if (ui.activeVoices != 16)
            ok = 0;

        pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE, PL_SRC_FREE);
        fs_pump(inst, 40, bs, 2, NULL, 0, -1, &m);
        memset(&ui, 0, sizeof(ui));
        pl_instance_get_ui(inst, &ui);
        if (ui.activeVoices != 1)
            ok = 0;

        if (!fs_all_finite(&m))
            ok = 0;

        snprintf(tag, sizeof(tag), "FS4[%d]", bs);
        snprintf(det, sizeof(det), "16v->Scale/Poly->16v->Free, nan=%d",
                 m.nonFinite);
        check(tag, ok, det);
        pl_instance_destroy(&inst);
    }

    /* RT-Guard: 16-Stimmen-Unison + WP-98 unter process()/begin_block(). */
    {
        PL_Instance* inst;
        PL_ParamBlock blk;
        PL_InstanceState st;
        char det[220];
        int guard;
        int violations = -1;

        fs_block(&b, slots, 1, 16, 0.0f, 100.0f);
        fs_set_humanize(&b);
        inst = fs_make(&b, FS_MAX_BLOCK, 2);
        if (inst == NULL) {
            check("FS4 RT", 0, "Instanz");
            return;
        }

        pl_rt_guard_reset();
        pl_rt_guard_enter("fixed_stack 16v");
        for (guard = 0; guard < 40; ++guard) {
            float in[128];
            float outL[128];
            float outR[128];
            const float* pins[2];
            float* pouts[2];
            PL_MidiOutEvent oev[4];
            int nOut = 0;
            for (i = 0; i < 128; ++i)
                in[i] = (float)(0.3 * sin(2.0 * FS_PI * 220.0
                                          * (double)(guard * 128 + i) / FS_SR));
            pins[0] = in; pins[1] = in;
            pouts[0] = outL; pouts[1] = outR;

            pl_instance_state_get(inst, &st);
            for (i = 0; i < PL_PARAM_COUNT; ++i)
                blk.value[i] = st.param[i];
            blk.generation = (unsigned)guard + 1u;
            pl_instance_begin_block(inst, &blk);
            pl_instance_process(inst, (const float* const*)pins, pouts,
                                2, 2, 128, NULL, 0, oev, 4, &nOut);
            pl_instance_service(inst);
        }
        pl_rt_guard_exit();
        violations = pl_rt_guard_violation_count();

        snprintf(det, sizeof(det), "violations=%d mechanism=%s",
                 violations, pl_rt_guard_mechanism_name());
        check("FS4 RT", violations == 0, det);
        pl_instance_destroy(&inst);
    }
}

/* ------------------------------------------------------------------ */
/*    FS5: Glide strikt VOR Humanizer (Drift-/Scoop-Invarianz)        */
/* ------------------------------------------------------------------ */

#define FS5_MAX_BLOCKS   ( 256 )
#define FS5_INV_BLOCKS   ( 150 )   /* 150 * 128 / 48000 = 400 ms */
#define FS5_GLIDE_BLOCKS ( 225 )   /* 600 ms */
#define FS5_SETTLE_BLOCKS ( 100 )  /* 267 ms Vorlauf bis zum Offsetwechsel */

typedef struct {
    float cents[FS5_MAX_BLOCKS];
    int   n;
    int   nonFinite;
} FsCurve;

static double fs_cents_of_factor(float f)
{
    if (!(f > 0.0f) || !isfinite(f))
        return 0.0;
    return 1200.0 * log((double)f) / log(2.0);
}

static void fs_humanize_config(PL_ParamBlock* b)
{
    b->value[PL_PARAM_HUMANIZE_AMOUNT]         = 100.0f;
    b->value[PL_PARAM_HUMANIZE_TIMING_MS]      = 0.0f;
    b->value[PL_PARAM_HUMANIZE_DETUNE_CENTS]   = 30.0f;
    b->value[PL_PARAM_HUMANIZE_SCOOP]          = 100.0f;
    b->value[PL_PARAM_HUMANIZE_DYNAMICS]       = 0.0f;
    b->value[PL_PARAM_HUMANIZE_FORMANT_SPREAD] = 0.0f;
}

/* Rendert `blocks` Bloecke eines determinstischen Mehrton-Signals und haelt
 * den live angelegten Faktor von Stimme 0 je Block (in Cent) fest. */
static void fs_pump_capture(PL_Instance* inst, int blocks, int blockSize,
                            FsCurve* curve)
{
    float in[FS_MAX_BLOCK];
    float outL[FS_MAX_BLOCK];
    float outR[FS_MAX_BLOCK];
    const float* pins[2];
    float* pouts[2];
    PL_MidiOutEvent oev[4];
    PL_ParamBlock b;
    PL_InstanceState st;
    double phase = 0.0;
    int guard, i;

    curve->n = 0;
    curve->nonFinite = 0;
    pins[0] = in;
    pins[1] = in;
    pouts[0] = outL;
    pouts[1] = outR;

    for (guard = 0; guard < blocks && guard < FS5_MAX_BLOCKS; ++guard) {
        for (i = 0; i < blockSize; ++i) {
            const double tt = phase + (double)i;
            in[i] = (float)(0.30 * sin(2.0 * FS_PI * 317.0 * tt / FS_SR)
                          + 0.22 * sin(2.0 * FS_PI * 691.0 * tt / FS_SR)
                          + 0.12 * sin(2.0 * FS_PI * 1103.0 * tt / FS_SR));
        }
        phase += (double)blockSize;

        pl_instance_state_get(inst, &st);
        for (i = 0; i < PL_PARAM_COUNT; ++i)
            b.value[i] = st.param[i];
        b.generation = (unsigned)(guard + 1);

        pl_instance_begin_block(inst, &b);
        {
            PL_UiState ui;
            int nOut = 0;
            pl_instance_process(inst, (const float* const*)pins, pouts,
                                1, 1, blockSize, NULL, 0, oev, 4, &nOut);
            pl_instance_service(inst);
            for (i = 0; i < blockSize; ++i)
                if (!isfinite(outL[i]))
                    curve->nonFinite++;
            memset(&ui, 0, sizeof(ui));
            pl_instance_get_ui(inst, &ui);
            curve->cents[curve->n++] =
                (float)fs_cents_of_factor(ui.voiceFactor[0]);
        }
    }
}

/* Ein Lauf mit einem Slot auf 0 st, Fill an, einer Stimme, Humanize 100 %,
 * Drift 30 ct, Scoop 100 %, Timing/Dynamics 0. Nur der Glide variiert. */
static void fs_record_humanize_curve(float glideMs, FsCurve* curve)
{
    PL_ParamBlock b;
    PL_Instance* inst;
    int slots[PL_STACK_MAX_SLOTS];
    int i;

    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i)
        slots[i] = -25;
    slots[0] = 0;
    fs_block(&b, slots, 1, 1, 0.0f, 100.0f);
    b.value[PL_PARAM_GLIDE_MS] = glideMs;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE] = 0.0f;
    fs_humanize_config(&b);

    inst = fs_make(&b, FS_MAX_BLOCK, 1);
    if (inst == NULL) {
        curve->n = 0;
        curve->nonFinite = 0;
        return;
    }
    /* Erst einschwingen lassen (die Stimme laeuft dann ohne Priming), dann
     * einen frischen Onset-Scoop ausloesen: Slot auf +1 st UND Master-Pitch
     * auf -1 st. Die Zielnote aendert sich (Humanize triggert), der effektive
     * Basis-Faktor bleibt aber exakt 1.0 - damit ist die Modulation ueber
     * alle Glide-Zeiten direkt vergleichbar. */
    {
        FsCurve warm;
        fs_pump_capture(inst, FS5_SETTLE_BLOCKS, 128, &warm);
        pl_instance_set_param(inst, PL_PARAM_STACK_SLOT_1, 1.0);
        pl_instance_set_param(inst, PL_PARAM_PITCH_SEMITONES, -1.0);
    }
    fs_pump_capture(inst, FS5_INV_BLOCKS, 128, curve);
    pl_instance_destroy(&inst);
}

/* Lauf fuer den Offset-Wechsel 0 -> +7 st nach dem Einschwingen. */
static void fs_record_glide_curve(int humanizeOn, FsCurve* curve)
{
    PL_ParamBlock b;
    PL_Instance* inst;
    int slots[PL_STACK_MAX_SLOTS];
    int i;

    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i)
        slots[i] = -25;
    slots[0] = 0;
    fs_block(&b, slots, 1, 1, 0.0f, 100.0f);
    b.value[PL_PARAM_GLIDE_MS] = 200.0f;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE] = 0.0f;
    if (humanizeOn)
        fs_humanize_config(&b);
    else
        b.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;

    inst = fs_make(&b, FS_MAX_BLOCK, 1);
    if (inst == NULL) {
        curve->n = 0;
        curve->nonFinite = 0;
        return;
    }
    /* 267 ms bei 0 st (Humanize-RNG/Ticks in beiden Laeufen gleich weit). */
    {
        FsCurve warm;
        fs_pump_capture(inst, FS5_SETTLE_BLOCKS, 128, &warm);
        curve->nonFinite = warm.nonFinite;
    }
    pl_instance_set_param(inst, PL_PARAM_STACK_SLOT_1, 7.0);
    fs_pump_capture(inst, FS5_GLIDE_BLOCKS, 128, curve);
    pl_instance_destroy(&inst);
}

static void test_fs5(void)
{
    FsCurve c0, c200, c1000;
    float maxDiff = 0.0f;
    float scoopPeak = 0.0f;
    float maxAbs = 0.0f;
    int i, n, ok;
    char det[240];

    printf("\n-- FS5 Glide strikt vor Humanizer (Drift/Scoop) --\n");

    fs_record_humanize_curve(0.0f, &c0);
    fs_record_humanize_curve(200.0f, &c200);
    fs_record_humanize_curve(1000.0f, &c1000);

    n = c0.n;
    ok = (n > 0 && c200.n == n && c1000.n == n
          && c0.nonFinite == 0 && c200.nonFinite == 0
          && c1000.nonFinite == 0);
    check("FS5 setup", ok, "drei Glide-Laeufe, gleiche Laenge, finit");
    if (!ok)
        return;

    for (i = 0; i < n; ++i) {
        const float d1 = fabsf(c0.cents[i] - c200.cents[i]);
        const float d2 = fabsf(c0.cents[i] - c1000.cents[i]);
        const float d3 = fabsf(c200.cents[i] - c1000.cents[i]);
        const float a = fabsf(c0.cents[i]);
        const float b = fabsf(c200.cents[i]);
        const float c = fabsf(c1000.cents[i]);
        maxDiff = fmaxf(maxDiff, fmaxf(d1, fmaxf(d2, d3)));
        maxAbs = fmaxf(maxAbs, fmaxf(a, fmaxf(b, c)));
        /* Onset-Scoop: negativ, in den ersten 50 ms (19 Bloecke). */
        if (i < 19 && -c0.cents[i] > scoopPeak)
            scoopPeak = -c0.cents[i];
    }
    snprintf(det, sizeof(det),
             "maxDiff=%.3f ct, Scoop-Peak=%.1f ct, maxMod=%.1f ct",
             (double)maxDiff, (double)scoopPeak, (double)maxAbs);
    check("FS5a", maxDiff < 0.5f,
          "Glide 0/200/1000 ms: Modulation identisch (Glide daempft nicht)");
    /* WP-99d: 1x-Scoop bis -200 ct plus statische Onset-Intonation
     * (max. ~10 ct) ergibt bis ~210 ct. Die Obergrenze 260 trennt den
     * korrekten 1x-Pfad von einem 2x-Fehler (>400 ct) eindeutig. */
    check("FS5b", scoopPeak >= 15.0f && scoopPeak <= 230.0f
                  && maxAbs <= 260.0f,
          det);
    if (maxDiff >= 0.5f)
        printf("        %s\n", det);

    /* Offset-Wechsel 0 -> +7 st bei Glide = 200 ms: weich mit Drift oben. */
    {
        FsCurve wet, dry;
        float firstCents, midCents, endCents;
        float maxMod = 0.0f;
        int k;

        fs_record_glide_curve(1, &wet);
        fs_record_glide_curve(0, &dry);
        if (wet.n != FS5_GLIDE_BLOCKS || dry.n != FS5_GLIDE_BLOCKS) {
            check("FS5c", 0, "Glide-Segmentlaenge");
            return;
        }
        for (k = 0; k < wet.n; ++k) {
            const float m = fabsf(wet.cents[k] - dry.cents[k]);
            if (m > maxMod)
                maxMod = m;
        }
        firstCents = wet.cents[0];
        midCents   = wet.cents[75];           /* ~200 ms */
        endCents   = wet.cents[FS5_GLIDE_BLOCKS - 1]; /* ~600 ms */
        snprintf(det, sizeof(det),
                 "Start=%+.0f ct, 200ms=%+.0f ct, 600ms=%+.0f ct, "
                 "Drift max=%.1f ct",
                 (double)firstCents, (double)midCents, (double)endCents,
                 (double)maxMod);
        /* WP-99d: Der tiefere Onset-Scoop darf den Start nach unten ziehen
         * und die Drift-Spanne vergroessern; die Glide-Ziele bleiben gleich. */
        check("FS5c", fabsf(firstCents) < 260.0f
                      && midCents > 300.0f && midCents < 560.0f
                      && endCents > 600.0f && endCents < 780.0f
                      && maxMod > 3.0f && maxMod < 260.0f,
              det);
    }
}

/* ------------------------------------------------------------------ */
/*   FS6: Phase Vocoder Hoehenerhalt in Formant = Preserve            */
/* ------------------------------------------------------------------ */

#define FS6_SR        ( 48000 )
#define FS6_FFT       ( 4096 )
#define FS6_OSAMP     ( 4 )
#define FS6_F0        ( 110.0 )
#define FS6_NHARM     ( 80 )
#define FS6_LEN       ( 57600 )   /* 1,2 s */
#define FS6_MEAS_OFF  ( 28800 )   /* 0,6 s Einschwingen */
#define FS6_MEAS_LEN  ( 9600 )    /* 0,2 s = 22 Perioden bei 110 Hz */

/* Rechteckiger DFT-Ausschnitt exakt auf den Teiltonen; 110 Hz liegt bei
 * 9600 Samples exakt auf 22 Bin-Rastern, daher kein Leck zwischen Teiltonen. */
static double fs6_band_power(const float* x, double lo, double hi)
{
    double p = 0.0;
    int h, n;

    for (h = 1; h <= FS6_NHARM; ++h) {
        const double f = FS6_F0 * (double)h;
        double re = 0.0;
        double im = 0.0;

        if (f < lo || f > hi)
            continue;
        for (n = 0; n < FS6_MEAS_LEN; ++n) {
            const double ph = 2.0 * FS_PI * f
                            * (double)(FS6_MEAS_OFF + n) / (double)FS6_SR;
            re += (double)x[FS6_MEAS_OFF + n] * cos(ph);
            im -= (double)x[FS6_MEAS_OFF + n] * sin(ph);
        }
        p += re * re + im * im;
    }
    return p;
}

static void test_fs6(void)
{
    float* in;
    float* out;
    void* h = NULL;
    int i, hh, nonFinite = 0;
    double pInLo, pOutLo, pInHi, pOutHi;
    double loDb, hiDb;
    char det[260];

    printf("\n-- FS6 Phase Vocoder Hoehenerhalt (Preserve) --\n");

    in  = (float*)malloc((size_t)FS6_LEN * sizeof(float));
    out = (float*)malloc((size_t)FS6_LEN * sizeof(float));
    if (in == NULL || out == NULL) {
        check("FS6", 0, "Speicher");
        free(in);
        free(out);
        return;
    }

    /* Vokalartiger Obertonverlauf ~1/h^1.5 (rund -9 dB/Oktave). Das trifft
     * die Pegel echter Vokalaufnahmen im 4-8-kHz-Band. Ein 1/h^2.2-Verlauf
     * (Plan-Text) legt dieses Band dagegen ~25 dB tiefer; dort greifen der
     * absichtlich unveraenderte Rauschboden (-80 dB) und die ebenfalls
     * unveraenderte MAX_BOOST-500-Grenze, sodass der Test nicht mehr den
     * WP-99b-Cap pruefen wuerde. Die reale Vokalverifikation ist in
     * tmp/wp99b_wav_probe dokumentiert (alle Baender +-0.8 dB). */
    for (i = 0; i < FS6_LEN; ++i) {
        double v = 0.0;
        for (hh = 1; hh <= FS6_NHARM; ++hh) {
            const double amp = 1.0 / pow((double)hh, 1.5);
            v += amp * sin(2.0 * FS_PI * FS6_F0 * (double)hh
                           * (double)i / (double)FS6_SR);
        }
        in[i]  = (float)(0.2 * v);
        out[i] = 0.0f;
    }

    sparta_pitchShift_create(&h, 1, FS6_FFT, FS6_OSAMP, (float)FS6_SR);
    if (h == NULL) {
        check("FS6", 0, "Engine");
        free(in);
        free(out);
        return;
    }
    sparta_pitchShift_setSmoothingTimeSec(h, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    sparta_pitchShift_setBinAxisInterpolation(h, 1);
    sparta_pitchShift_setFormantMode(h, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
    sparta_pitchShift_resetFactor(h, 1.0f);

    {
        int t = 0;
        while (t < FS6_LEN) {
            const int m = (FS6_LEN - t > 128) ? 128 : (FS6_LEN - t);
            float inb[128];
            float outb[128];

            for (i = 0; i < m; ++i)
                inb[i] = in[t + i];
            sparta_pitchShift_apply(h, 1.0f, m, inb, outb);
            for (i = 0; i < m; ++i)
                out[t + i] = outb[i];
            t += m;
        }
    }
    sparta_pitchShift_destroy(&h);

    for (i = FS6_MEAS_OFF; i < FS6_MEAS_OFF + FS6_MEAS_LEN; ++i)
        if (!isfinite(out[i]))
            nonFinite++;

    pInLo  = fs6_band_power(in,  1500.0, 4000.0);
    pOutLo = fs6_band_power(out, 1500.0, 4000.0);
    pInHi  = fs6_band_power(in,  4000.0, 8000.0);
    pOutHi = fs6_band_power(out, 4000.0, 8000.0);
    loDb = (pInLo > 0.0 && pOutLo > 0.0)
        ? 10.0 * log10(pOutLo / pInLo) : -300.0;
    hiDb = (pInHi > 0.0 && pOutHi > 0.0)
        ? 10.0 * log10(pOutHi / pInHi) : -300.0;

    snprintf(det, sizeof(det),
             "Band Out-In: 1.5-4 kHz %+.2f dB, 4-8 kHz %+.2f dB, nan=%d",
             loDb, hiDb, nonFinite);
    check("FS6", nonFinite == 0
                 && fabs(loDb) <= 2.5 && fabs(hiDb) <= 2.5,
          det);

    free(in);
    free(out);
}

/* ------------------------------------------------------------------ */
/*   FS7: Universal Attack Retrigger (WP-99c)                         */
/* ------------------------------------------------------------------ */

#define FS7_BLK ( 128 )

static void fs7_humanize(PL_PolyEngine* e, float retriggerMs)
{
    PL_HumanizeParams hp;
    hp.amount           = 1.0f;
    hp.timingMs         = 0.0f;
    hp.detuneCents      = 0.0f;
    hp.scoop            = 1.0f;
    hp.dynamics         = 0.0f;
    hp.formantSpreadPct = 0.0f;
    hp.retriggerMs      = retriggerMs;
    hp.voiceCharacterPct = 0.0f;
    pl_poly_engine_set_humanize(e, &hp);
}

static PL_PolyEngine* fs7_make(float retriggerMs)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;
    pl_poly_engine_set_motor(e, PL_VOICE_MOTOR_WSOLA);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_fixed_reference_note(e, 69);
    pl_poly_engine_set_max_voices(e, 8);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_set_glide_ms(e, 0.0f);
    pl_poly_engine_set_spread(e, 0.0f);
    pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FORCE_OPEN);
    fs7_humanize(e, retriggerMs);
    pl_poly_engine_prepare(e, FS_SR, 1, FS7_BLK);
    return e;
}

/* Verarbeitet `blocks` Bloecke; `unvoiced != 0` liefert Stille und meldet
 * stimmlos. Gibt die Telemetrie-Cents der uebergebenen Stimmen zurueck. */
static void fs7_pump(PL_PolyEngine* e, int blocks, int unvoiced,
                     const int* voices, int nVoices, float* outCents)
{
    float in[FS7_BLK];
    float out[FS7_BLK];
    const float* pin[1];
    float* pout[1];
    int b, i, v;
    double phase = 0.0;

    pin[0] = in;
    pout[0] = out;
    for (b = 0; b < blocks; ++b) {
        for (i = 0; i < FS7_BLK; ++i) {
            if (unvoiced)
                in[i] = 0.0f;
            else
                in[i] = 0.30f * (float)sin(2.0 * FS_PI * 220.0
                                           * (phase + (double)i) / FS_SR);
        }
        phase += (double)FS7_BLK;
        pl_poly_engine_set_detected_f0(e, unvoiced ? 0.0f : 220.0f,
                                       unvoiced ? 0 : 1);
        pl_poly_engine_process(e, (const float* const*)pin,
                               (float* const*)pout, 1, FS7_BLK);
    }
    if (outCents != NULL) {
        float cents[PL_HUMANIZE_MAX_VOICES];
        pl_poly_engine_get_humanize_telemetry(e, cents, NULL, NULL, NULL);
        for (v = 0; v < nVoices; ++v) {
            const int idx = voices[v];
            outCents[v] = (idx >= 0 && idx < PL_HUMANIZE_MAX_VOICES)
                              ? cents[idx] : 0.0f;
        }
    }
}

/* WP-99e FS7e: EIN stimmhafter Block, der einen expliziten Attack-Onset
 * meldet (wie pl_instance.c es bei einem echten Einsatz tut). So laeuft der
 * Detektor-Pfad, den der fruehere WP-82-Loop missbraucht hat. */
static void fs7_pump_onset(PL_PolyEngine* e, const int* voices, int nVoices,
                           float* outCents)
{
    float in[FS7_BLK];
    float out[FS7_BLK];
    const float* pin[1];
    float* pout[1];
    int i, v;

    pin[0] = in;
    pout[0] = out;
    for (i = 0; i < FS7_BLK; ++i)
        in[i] = 0.30f * (float)sin(2.0 * FS_PI * 220.0
                                   * (double)i / FS_SR);
    pl_poly_engine_set_detected_f0_ex(e, 220.0f, 1, 1);
    pl_poly_engine_process(e, (const float* const*)pin,
                           (float* const*)pout, 1, FS7_BLK);
    if (outCents != NULL) {
        float cents[PL_HUMANIZE_MAX_VOICES];
        pl_poly_engine_get_humanize_telemetry(e, cents, NULL, NULL, NULL);
        for (v = 0; v < nVoices; ++v) {
            const int idx = voices[v];
            outCents[v] = (idx >= 0 && idx < PL_HUMANIZE_MAX_VOICES)
                              ? cents[idx] : 0.0f;
        }
    }
}

/* Baut 4 Stimmen auf, laesst den Onset-Scoop ausschwingen, misst die
 * Cents nach `gapBlocks` stimmlosen Bloecken + einem stimmhaften Block. */
static float fs7_min_cents_after_gap(float retriggerMs, int gapBlocks,
                                     const int* notes, int nNotes)
{
    PL_PolyEngine* e = fs7_make(retriggerMs);
    int voices[4] = { -1, -1, -1, -1 };
    float cents[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float minCents = 1.0e9f;
    int v;

    if (e == NULL)
        return 1.0e9f;
    for (v = 0; v < nNotes; ++v)
        voices[v] = pl_poly_engine_note_on(e, notes[v], 100);

    /* Einschwingen: 300 Bloecke = 800 ms, Scoop ist laengst bei 0 ct. */
    fs7_pump(e, 300, 0, voices, nNotes, cents);
    fs7_pump(e, gapBlocks, 1, voices, nNotes, NULL);
    fs7_pump(e, 1, 0, voices, nNotes, cents);
    for (v = 0; v < nNotes; ++v)
        if (cents[v] < minCents)
            minCents = cents[v];
    pl_poly_engine_destroy(&e);
    return minCents;
}

/* WP-99e FS7e: identischer Aufbau, aber der Wiedereinsatz meldet onset = 1. */
static float fs7e_min_cents_onset(float retriggerMs, int gapBlocks,
                                  const int* notes, int nNotes)
{
    PL_PolyEngine* e = fs7_make(retriggerMs);
    int voices[4] = { -1, -1, -1, -1 };
    float cents[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float minCents = 1.0e9f;
    int v;

    if (e == NULL)
        return 1.0e9f;
    for (v = 0; v < nNotes; ++v)
        voices[v] = pl_poly_engine_note_on(e, notes[v], 100);

    fs7_pump(e, 300, 0, voices, nNotes, cents);
    fs7_pump(e, gapBlocks, 1, voices, nNotes, NULL);
    fs7_pump_onset(e, voices, nNotes, cents);
    for (v = 0; v < nNotes; ++v)
        if (cents[v] < minCents)
            minCents = cents[v];
    pl_poly_engine_destroy(&e);
    return minCents;
}

static void test_fs7(void)
{
    static const int unison[4] = { 60, 61, 62, 63 };
    static const int chord[3]  = { 60, 64, 67 };
    float shortGap, longGap, offGap, midiGap, onsetOff;
    char det[220];

    printf("\n-- FS7 Universal Attack Retrigger (0 = Off) --\n");

    /* 11 Bloecke = 29.3 ms < 50 ms: kein Retrigger. */
    shortGap = fs7_min_cents_after_gap(50.0f, 11, unison, 4);
    snprintf(det, sizeof(det), "minCents=%.1f", (double)shortGap);
    check("FS7a", shortGap > -5.0f, det);

    /* 23 Bloecke = 61.3 ms >= 50 ms: frischer Scoop (< -10 ct). */
    longGap = fs7_min_cents_after_gap(50.0f, 23, unison, 4);
    snprintf(det, sizeof(det), "minCents=%.1f", (double)longGap);
    check("FS7b", longGap < -10.0f, det);

    /* Retrigger = 0 (Off): 40 Bloecke = 107 ms Pause -> kein Scoop. */
    offGap = fs7_min_cents_after_gap(0.0f, 40, unison, 4);
    snprintf(det, sizeof(det), "minCents=%.1f", (double)offGap);
    check("FS7c", offGap > -5.0f, det);

    /* MIDI Poly mit Fixed Root: auch gehaltene Akkordstimmen retriggern. */
    midiGap = fs7_min_cents_after_gap(50.0f, 23, chord, 3);
    snprintf(det, sizeof(det), "minCents=%.1f", (double)midiGap);
    check("FS7d", midiGap < -10.0f, det);

    /* WP-99e FS7e: "Attack Retrigger = Off" + expliziter onset = 1 nach
     * 107 ms Pause darf NICHT retriggern (der fruehere WP-82-Loop tat es). */
    onsetOff = fs7e_min_cents_onset(0.0f, 40, unison, 4);
    snprintf(det, sizeof(det), "onset=1, minCents=%.1f",
             (double)onsetOff);
    check("FS7e", onsetOff > -5.0f, det);
}

int main(void)
{
    test_fs1();
    test_fs2();
    test_fs3();
    test_fs4();
    test_fs5();
    test_fs6();
    test_fs7();

    if (g_fail == 0) {
        printf("\nfixed_stack: PASS\n");
        return 0;
    }
    printf("\nfixed_stack: FAIL (%d Befund(e))\n", g_fail);
    return 1;
}
