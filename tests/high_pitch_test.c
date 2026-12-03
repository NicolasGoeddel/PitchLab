/*
 * PitchLab - WP-86: Hochton-/Pfeif-Erkennung bis 4 kHz (synthetisch).
 *
 * Reiner C11-Test gegen den echten, kompilierten Pl_PitchDetector - KEINE
 * Abhaengigkeit von datasets/ und keine Referenz-Goldens. Alle Signale werden
 * deterministisch erzeugt, damit der Test ueberall gleich laeuft.
 *
 *   HP1  Synthetische Hochtoene 1350..3950 Hz (reiner Sinus + Floetenklang)
 *        bei 44,1/48/96 kHz (+-15 Cent, keine Oktavfehler) sowie ein langsamer
 *        Pfeif-Glide 600 -> 3600 -> 600 Hz (+-50 Cent, keine Oktavabfaelle).
 *   HP2  Bei pitchMaxHz = 1200 Hz werden 1800/3000 Hz nicht als Hochton
 *        gemeldet (<= 1210 Hz oder unvoiced); ein 220-Hz-Vokalsignal wird
 *        stabil erkannt und ist deterministisch (bitgleiche Wiederholung).
 *   HP3  Vokal-/Bass-Oberton-Schutz bei pitchMaxHz = 4000 Hz: 110/220/392 Hz
 *        mit starken Obertoenen und 41,2 Hz E1-Bass erzeugen KEINEN falschen
 *        Hochton-Sprung (> 1200 Hz) und bleiben +-20 Cent am Grundton.
 *   HP4  Atem-/Rumpel-Immunitaet: 2800-Hz-Pfeifton (0,08) mit 60-Hz-Rumpeln
 *        (0,12) bleibt bei pitchMaxHz = 4000 Hz auf 2800 Hz (+-25 Cent).
 *   HP5  Gehaltenes C6 (1046,5 Hz) bei pitchMaxHz = 2638 Hz: keine
 *        C5-Oktavausreisser (0 Frames < 750 Hz), >= 98 % +-20 Cent.
 *   HP6  G2-Gesang + leiser Atem-Tail bei C6 -> echtes C6-Pfeifen
 *        (pitchMaxHz = 2638 Hz): 0 Hochton-Spruenge im Atem-Tail, danach
 *        sauberer Lock auf 1046,5 Hz +-20 Cent.
 *
 * Der RT-Guard umschliesst jeden process()-Aufruf: der Analysepfad darf im
 * Audio-Thread weder allokieren noch freigeben. ctest-Name `high_pitch`,
 * Label `core`.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

#include "pl_pitch_detect.h"
#include "pl_rt_guard.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HP_MAX_FRAMES   ( 8192 )
#define HP_BLOCK        ( 128 )

typedef struct {
    int   voiced;
    float f0;
    float confidence;
    int   midiNote;
    float cents;
    int   hostPos;
} HpFrame;

static int g_checks = 0;
static int g_fails  = 0;

static void hp_check(int cond, const char* what)
{
    g_checks++;
    if (!cond) {
        g_fails++;
        printf("FAIL: %s\n", what);
    }
}

static double hp_cents(double f, double ref)
{
    if (f <= 0.0 || ref <= 0.0)
        return 1e9;
    return 1200.0 * (log(f / ref) / log(2.0));
}

/* Analysiert das Signal blockweise und sammelt alle abgeschlossenen Frames.
 * Rueckgabe: Anzahl Frames (>= 0) oder -1 bei RT-Guard-Verstoss/Fehler. */
static int hp_run(const float* x, int n, int sr, float maxHz,
                  HpFrame* frames, int maxFrames)
{
    PL_PitchDetector* d;
    int pos;
    int count = 0;
    int rtViol;

    if (n < 4096 || frames == NULL || maxFrames <= 0)
        return -1;

    d = pl_pitch_detect_create();
    if (d == NULL)
        return -1;

    pl_pitch_detect_prepare(d, (double)sr);
    pl_pitch_detect_setMaxHz(d, maxHz);

    pl_rt_guard_reset();
    for (pos = 0; pos + HP_BLOCK <= n; pos += HP_BLOCK) {
        PL_PitchResult r;
        int fp = 0;
        int got;

        memset(&r, 0, sizeof(r));
        pl_rt_guard_enter("high_pitch process");
        got = pl_pitch_detect_process(d, x + pos, HP_BLOCK, &r, &fp);
        pl_rt_guard_exit();

        if (got && count < maxFrames) {
            frames[count].voiced     = r.voiced;
            frames[count].f0         = r.f0;
            frames[count].confidence = r.confidence;
            frames[count].midiNote   = r.midiNote;
            frames[count].cents      = r.cents;
            frames[count].hostPos    = pos + fp;
            count++;
        }
    }

    rtViol = pl_rt_guard_violation_count();
    pl_pitch_detect_destroy(&d);

    if (rtViol != 0) {
        printf("FAIL: RT-Guard meldet %d Verstoss/Verstoesse im process()-Pfad\n",
               rtViol);
        return -1;
    }
    return count;
}

static void hp_gen_tone(float* x, int n, int sr, double f, double h2, double amp)
{
    int i;
    for (i = 0; i < n; i++) {
        double t = (double)i / (double)sr;
        double v = sin(2.0 * M_PI * f * t);
        if (h2 > 0.0)
            v += h2 * sin(2.0 * M_PI * 2.0 * f * t);
        x[i] = (float)(amp * v);
    }
}

/* Log-frequenter Dreiecks-Glide fLo -> fHi -> fLo ueber durTotal Sekunden. */
static double hp_glide_hz(double t, double durTotal, double fLo, double fHi)
{
    double frac = t / durTotal;
    double u;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    if (frac < 0.5) {
        u = frac / 0.5;
        return fLo * pow(fHi / fLo, u);
    }
    u = (frac - 0.5) / 0.5;
    return fHi * pow(fLo / fHi, u);
}

static void hp_gen_glide(float* x, int n, int sr, double durTotal,
                         double fLo, double fHi, double amp)
{
    double phase = 0.0;
    int i;
    for (i = 0; i < n; i++) {
        double t = (double)i / (double)sr;
        double f = hp_glide_hz(t, durTotal, fLo, fHi);
        x[i] = (float)(amp * sin(phase));
        phase += 2.0 * M_PI * f / (double)sr;
    }
}

/* Vokal-/Instrumentenklang: Grundton + Obertoene, die mittleren Lagen
 * (1300..3000 Hz) leicht betont, damit der Hochton-Pfad echte Verlockungen
 * bekommt. */
static void hp_gen_harmonic(float* x, int n, int sr, double f0,
                            int maxHarm, double amp)
{
    int i, k;
    int kmax = maxHarm;
    if (kmax < 1)
        kmax = 1;
    for (i = 0; i < n; i++) {
        double t = (double)i / (double)sr;
        double v = 0.0;
        for (k = 1; k <= kmax; k++) {
            double fk = f0 * (double)k;
            double a = 1.0 / (double)k;
            if (fk >= 1300.0 && fk <= 3000.0)
                a *= 1.6;
            if (fk >= 0.45 * (double)sr)
                break;
            v += a * sin(2.0 * M_PI * fk * t);
        }
        x[i] = (float)(amp * v);
    }
}

/* ------------------------------------------------------------------------- */
/* HP1a: Hochtoene bei 44,1/48/96 kHz                                        */
/* ------------------------------------------------------------------------- */
static void hp1_tones(void)
{
    static const double tones[6] = { 1350.0, 1800.0, 2400.0,
                                     3100.0, 3600.0, 3950.0 };
    static const int rates[3] = { 44100, 48000, 96000 };
    static const double h2s[2] = { 0.0, 0.15 };
    int ri, ti, hi;

    for (ri = 0; ri < 3; ri++) {
        int sr = rates[ri];
        int n = sr * 2;
        float* x = (float*)malloc((size_t)n * sizeof(float));
        HpFrame* frames = (HpFrame*)malloc(sizeof(HpFrame) * HP_MAX_FRAMES);
        if (x == NULL || frames == NULL) {
            free(x); free(frames);
            hp_check(0, "HP1 Speicher");
            return;
        }

        for (ti = 0; ti < 6; ti++) {
            for (hi = 0; hi < 2; hi++) {
                int nf, i;
                int valid = 0, voiced = 0, inTune = 0, oct = 0, badMidi = 0;
                char what[128];

                hp_gen_tone(x, n, sr, tones[ti], h2s[hi], 0.25);

                nf = hp_run(x, n, sr, 4000.0f, frames, HP_MAX_FRAMES);
                hp_check(nf > 0, "HP1 Frames vorhanden");
                if (nf <= 0)
                    continue;

                for (i = 0; i < nf; i++) {
                    double c;
                    if (frames[i].hostPos < (int)(0.6 * (double)sr))
                        continue;
                    valid++;
                    if (!frames[i].voiced)
                        continue;
                    voiced++;
                    c = hp_cents((double)frames[i].f0, tones[ti]);
                    if (fabs(c) <= 15.0)
                        inTune++;
                    if (fabs(c) > 900.0)
                        oct++;
                    if (frames[i].midiNote < 0 || frames[i].midiNote > 107)
                        badMidi++;
                }

                snprintf(what, sizeof(what),
                         "HP1 %g Hz @%d Hz h2=%.2f: voiced=%d/%d inTune=%d oct=%d badMidi=%d",
                         tones[ti], sr, h2s[hi], voiced, valid, inTune, oct, badMidi);
                hp_check(valid > 0, "HP1 gueltige Frames");
                hp_check(voiced >= (int)(0.95 * (double)valid), what);
                hp_check(inTune >= (int)(0.95 * (double)voiced), what);
                hp_check(oct == 0, what);
                hp_check(badMidi == 0, what);
            }
        }
        free(x);
        free(frames);
    }
}

/* ------------------------------------------------------------------------- */
/* HP1b: Pfeif-Glide 600 -> 3600 -> 600 Hz (langsam, 16 s)                   */
/* ------------------------------------------------------------------------- */
static void hp1_glide(void)
{
    static const int rates[3] = { 44100, 48000, 96000 };
    const double dur = 16.0;
    int ri;

    for (ri = 0; ri < 3; ri++) {
        int sr = rates[ri];
        int n = (int)(dur * (double)sr);
        float* x = (float*)malloc((size_t)n * sizeof(float));
        HpFrame* frames = (HpFrame*)malloc(sizeof(HpFrame) * HP_MAX_FRAMES);
        int nf, i;
        int valid = 0, voiced = 0, inTune = 0, oct = 0;
        char what[128];

        if (x == NULL || frames == NULL) {
            free(x); free(frames);
            hp_check(0, "HP1 Glide Speicher");
            return;
        }
        hp_gen_glide(x, n, sr, dur, 600.0, 3600.0, 0.25);
        nf = hp_run(x, n, sr, 4000.0f, frames, HP_MAX_FRAMES);
        hp_check(nf > 0, "HP1 Glide Frames vorhanden");
        if (nf > 0) {
            for (i = 0; i < nf; i++) {
                double t, truth, c;
                if (frames[i].hostPos < (int)(0.8 * (double)sr))
                    continue;
                if (frames[i].hostPos > n - (int)(0.2 * (double)sr))
                    continue;
                valid++;
                if (!frames[i].voiced)
                    continue;
                voiced++;
                t = (double)frames[i].hostPos / (double)sr;
                truth = hp_glide_hz(t, dur, 600.0, 3600.0);
                c = hp_cents((double)frames[i].f0, truth);
                if (fabs(c) <= 50.0)
                    inTune++;
                if (fabs(c) > 900.0)
                    oct++;
            }
            snprintf(what, sizeof(what),
                     "HP1 Glide @%d Hz: voiced=%d/%d inTune50=%d oct=%d",
                     sr, voiced, valid, inTune, oct);
            hp_check(valid > 0, "HP1 Glide gueltige Frames");
            hp_check(voiced >= (int)(0.95 * (double)valid), what);
            hp_check(inTune >= (int)(0.95 * (double)voiced), what);
            hp_check(oct == 0, what);
        }
        free(x);
        free(frames);
    }
}

/* ------------------------------------------------------------------------- */
/* HP2: Default 1200 Hz - keine Hochtoene, 220 Hz stabil + deterministisch   */
/* ------------------------------------------------------------------------- */
static void hp2_default_range(void)
{
    const int sr = 48000;
    const int n = sr * 3;
    float* x = (float*)malloc((size_t)n * sizeof(float));
    HpFrame* f1 = (HpFrame*)malloc(sizeof(HpFrame) * HP_MAX_FRAMES);
    HpFrame* f2 = (HpFrame*)malloc(sizeof(HpFrame) * HP_MAX_FRAMES);
    HpFrame* f3 = (HpFrame*)malloc(sizeof(HpFrame) * HP_MAX_FRAMES);
    int nf, i;
    int high = 0;
    int valid = 0, voiced = 0, inTune = 0, midiOk = 0;

    if (x == NULL || f1 == NULL || f2 == NULL || f3 == NULL) {
        free(x); free(f1); free(f2); free(f3);
        hp_check(0, "HP2 Speicher");
        return;
    }

    /* 1800 Hz und 3000 Hz duerfen bei maxHz = 1200 nie als Hochton erscheinen. */
    hp_gen_tone(x, n, sr, 1800.0, 0.0, 0.25);
    nf = hp_run(x, n, sr, 1200.0f, f1, HP_MAX_FRAMES);
    hp_check(nf > 0, "HP2 1800 Frames");
    for (i = 0; i < nf; i++)
        if (f1[i].voiced && f1[i].f0 > 1210.0f)
            high++;
    hp_check(high == 0, "HP2 1800 Hz nicht als Hochton bei maxHz=1200");

    hp_gen_tone(x, n, sr, 3000.0, 0.0, 0.25);
    nf = hp_run(x, n, sr, 1200.0f, f2, HP_MAX_FRAMES);
    hp_check(nf > 0, "HP2 3000 Frames");
    high = 0;
    for (i = 0; i < nf; i++)
        if (f2[i].voiced && f2[i].f0 > 1210.0f)
            high++;
    hp_check(high == 0, "HP2 3000 Hz nicht als Hochton bei maxHz=1200");

    /* 220-Hz-Vokalsignal: stabil, korrekt und zweimal bitgleich. */
    for (i = 0; i < n; i++) {
        double t = (double)i / (double)sr;
        double v = sin(2.0 * M_PI * 220.0 * t)
                 + 0.30 * sin(2.0 * M_PI * 440.0 * t)
                 + 0.20 * sin(2.0 * M_PI * 660.0 * t);
        x[i] = (float)(0.25 * v);
    }
    nf = hp_run(x, n, sr, 1200.0f, f1, HP_MAX_FRAMES);
    hp_check(nf > 0, "HP2 220 Frames (1)");
    hp_check(hp_run(x, n, sr, 1200.0f, f3, HP_MAX_FRAMES) == nf,
             "HP2 220 Frames (2) gleiche Anzahl");
    if (nf > 0) {
        for (i = 0; i < nf; i++) {
            if (f1[i].hostPos < (int)(0.6 * (double)sr))
                continue;
            valid++;
            if (!f1[i].voiced)
                continue;
            voiced++;
            if (fabs(hp_cents((double)f1[i].f0, 220.0)) <= 15.0)
                inTune++;
            if (f1[i].midiNote == 57)
                midiOk++;
        }
        hp_check(voiced >= (int)(0.95 * (double)valid), "HP2 220 Hz voiced");
        hp_check(inTune >= (int)(0.95 * (double)voiced), "HP2 220 Hz +-15 Cent");
        hp_check(midiOk >= (int)(0.95 * (double)voiced), "HP2 220 Hz MIDI A3=57");

        /* Bitgleiche Wiederholung (f0/confidence/midiNote/cents). */
        {
            int same = 1;
            for (i = 0; i < nf && i < HP_MAX_FRAMES; i++) {
                if (f1[i].voiced != f3[i].voiced
                    || f1[i].f0 != f3[i].f0
                    || f1[i].confidence != f3[i].confidence
                    || f1[i].midiNote != f3[i].midiNote
                    || f1[i].cents != f3[i].cents) {
                    same = 0;
                    break;
                }
            }
            hp_check(same, "HP2 220 Hz deterministisch bitgleich");
        }
    }

    free(x); free(f1); free(f2); free(f3);
}

/* ------------------------------------------------------------------------- */
/* HP3: Vokal-/Bass-Oberton-Schutz bei 4000 Hz                               */
/* ------------------------------------------------------------------------- */
static void hp3_vocal_bass_guard(void)
{
    static const double fund[4] = { 110.0, 220.0, 392.0, 41.2 };
    static const int maxHarm[4] = { 40, 30, 24, 20 };
    const int sr = 48000;
    const int n = sr * 3;
    float* x = (float*)malloc((size_t)n * sizeof(float));
    HpFrame* frames = (HpFrame*)malloc(sizeof(HpFrame) * HP_MAX_FRAMES);
    int ci;

    if (x == NULL || frames == NULL) {
        free(x); free(frames);
        hp_check(0, "HP3 Speicher");
        return;
    }

    for (ci = 0; ci < 4; ci++) {
        int nf, i;
        int valid = 0, voiced = 0, inRange = 0, inTune = 0, falseHigh = 0;
        char what[128];

        hp_gen_harmonic(x, n, sr, fund[ci], maxHarm[ci], 0.20);
        nf = hp_run(x, n, sr, 4000.0f, frames, HP_MAX_FRAMES);
        hp_check(nf > 0, "HP3 Frames vorhanden");
        if (nf <= 0)
            continue;

        for (i = 0; i < nf; i++) {
            if (frames[i].hostPos < (int)(1.0 * (double)sr))
                continue;
            valid++;
            if (!frames[i].voiced)
                continue;
            voiced++;
            if (frames[i].f0 > 1200.0f)
                falseHigh++;
            else {
                inRange++;
                if (fabs(hp_cents((double)frames[i].f0, fund[ci])) <= 20.0)
                    inTune++;
            }
        }
        snprintf(what, sizeof(what),
                 "HP3 %g Hz: voiced=%d/%d inRange=%d inTune20=%d falseHigh=%d",
                 fund[ci], voiced, valid, inRange, inTune, falseHigh);
        hp_check(falseHigh == 0, what);
        hp_check(voiced >= (int)(0.80 * (double)valid), what);
        hp_check(inRange >= (int)(0.95 * (double)voiced), what);
        hp_check(inTune >= (int)(0.90 * (double)inRange), what);
    }

    free(x);
    free(frames);
}

/* ------------------------------------------------------------------------- */
/* HP4: 2800-Hz-Pfeifton mit 60-Hz-Rumpeln                                    */
/* ------------------------------------------------------------------------- */
static void hp4_rumble(void)
{
    const int sr = 48000;
    const int n = sr * 3;
    float* x = (float*)malloc((size_t)n * sizeof(float));
    HpFrame* frames = (HpFrame*)malloc(sizeof(HpFrame) * HP_MAX_FRAMES);
    int nf, i;
    int valid = 0, voiced = 0, inTune = 0;

    if (x == NULL || frames == NULL) {
        free(x); free(frames);
        hp_check(0, "HP4 Speicher");
        return;
    }

    for (i = 0; i < n; i++) {
        double t = (double)i / (double)sr;
        double v = 0.08 * sin(2.0 * M_PI * 2800.0 * t)
                 + 0.12 * sin(2.0 * M_PI * 60.0 * t);
        x[i] = (float)v;
    }

    nf = hp_run(x, n, sr, 4000.0f, frames, HP_MAX_FRAMES);
    hp_check(nf > 0, "HP4 Frames vorhanden");
    if (nf > 0) {
        for (i = 0; i < nf; i++) {
            if (frames[i].hostPos < (int)(0.8 * (double)sr))
                continue;
            valid++;
            if (!frames[i].voiced)
                continue;
            voiced++;
            if (fabs(hp_cents((double)frames[i].f0, 2800.0)) <= 25.0)
                inTune++;
        }
        hp_check(valid > 0, "HP4 gueltige Frames");
        hp_check(voiced >= (int)(0.85 * (double)valid), "HP4 voiced mit Rumpeln");
        hp_check(inTune >= (int)(0.85 * (double)voiced),
                 "HP4 2800 Hz +-25 Cent trotz 60-Hz-Rumpeln");
    }

    free(x);
    free(frames);
}

/* Deterministisches, leichtes Rauschen (LCG) fuer realistische Signale. */
static double hp_noise(uint32_t* state)
{
    *state = *state * 1664525u + 1013904223u;
    return ((double)(*state >> 8) / 16777216.0) - 0.5;   /* -0,5 .. 0,5 */
}

/* ------------------------------------------------------------------------- */
/* HP5: gehaltenes C6 bei pitchMaxHz = 2638 Hz (kein C5-Oktavausreisser)      */
/* ------------------------------------------------------------------------- */
static void hp5_c6_whistle(void)
{
    const int sr = 48000;
    const int n = sr * 3 / 2;              /* 1,5 s */
    const double f = 1046.5;
    float* x = (float*)malloc((size_t)n * sizeof(float));
    HpFrame* frames = (HpFrame*)malloc(sizeof(HpFrame) * HP_MAX_FRAMES);
    uint32_t seed = 0x51A7u;
    int nf, i;
    int valid = 0, voiced = 0, under = 0, inTune = 0;
    char what[128];

    if (x == NULL || frames == NULL) {
        free(x); free(frames);
        hp_check(0, "HP5 Speicher");
        return;
    }

    for (i = 0; i < n; i++) {
        double t = (double)i / (double)sr;
        x[i] = (float)(0.20 * sin(2.0 * M_PI * f * t)
                       + 0.004 * hp_noise(&seed));
    }

    nf = hp_run(x, n, sr, 2638.0f, frames, HP_MAX_FRAMES);
    hp_check(nf > 0, "HP5 Frames vorhanden");
    if (nf > 0) {
        for (i = 0; i < nf; i++) {
            if (frames[i].hostPos < (int)(0.6 * (double)sr))
                continue;
            valid++;
            if (!frames[i].voiced)
                continue;
            voiced++;
            if (frames[i].f0 < 750.0f)
                under++;
            if (fabs(hp_cents((double)frames[i].f0, f)) <= 20.0)
                inTune++;
        }
        snprintf(what, sizeof(what),
                 "HP5 C6: voiced=%d/%d under750=%d inTune20=%d",
                 voiced, valid, under, inTune);
        hp_check(valid > 0, "HP5 gueltige Frames");
        hp_check(voiced >= (int)(0.95 * (double)valid), what);
        hp_check(under == 0, what);
        hp_check(inTune >= (int)(0.98 * (double)voiced), what);
    }

    free(x);
    free(frames);
}

/* ------------------------------------------------------------------------- */
/* HP6: G2 + leiser Atem-Tail -> echtes C6-Pfeifen (pitchMaxHz = 2638 Hz)     */
/* ------------------------------------------------------------------------- */
static void hp6_breath_then_whistle(void)
{
    const int sr = 48000;
    const int nG2 = (int)(0.8 * (double)sr);
    const int nBr = (int)(0.04 * (double)sr);
    const int nWh = (int)(0.5 * (double)sr);
    const int n = nG2 + nBr + nWh;
    const double fC6 = 1046.5;
    float* x = (float*)malloc((size_t)n * sizeof(float));
    HpFrame* frames = (HpFrame*)malloc(sizeof(HpFrame) * HP_MAX_FRAMES);
    uint32_t seed = 0x2B6Du;
    int nf, i;
    int breathValid = 0, breathJump = 0;
    int whValid = 0, whVoiced = 0, whInTune = 0;
    int brStart = nG2, brEnd = nG2 + nBr;
    int whEval = nG2 + nBr + (int)(0.06 * (double)sr);
    char what[128];

    if (x == NULL || frames == NULL) {
        free(x); free(frames);
        hp_check(0, "HP6 Speicher");
        return;
    }

    /* 0,8 s obertonreiches G2 (98 Hz, Amp 0,25). */
    hp_gen_harmonic(x, nG2, sr, 98.0, 30, 0.25);
    /* 40 ms leises Atem-Zischen/Mundraum-Resonanz um C6. */
    for (i = 0; i < nBr; i++) {
        int idx = nG2 + i;
        double t = (double)idx / (double)sr;
        x[idx] = (float)(0.012 * sin(2.0 * M_PI * fC6 * t)
                         + 0.003 * hp_noise(&seed));
    }
    /* 0,5 s echtes, deutliches C6-Pfeifen (Amp 0,15). */
    for (i = 0; i < nWh; i++) {
        int idx = nG2 + nBr + i;
        double t = (double)idx / (double)sr;
        x[idx] = (float)(0.15 * sin(2.0 * M_PI * fC6 * t)
                         + 0.003 * hp_noise(&seed));
    }

    nf = hp_run(x, n, sr, 2638.0f, frames, HP_MAX_FRAMES);
    hp_check(nf > 0, "HP6 Frames vorhanden");
    if (nf > 0) {
        for (i = 0; i < nf; i++) {
            int hp = frames[i].hostPos;
            if (hp >= brStart && hp < brEnd) {
                breathValid++;
                if (frames[i].voiced && frames[i].f0 > 500.0f)
                    breathJump++;
            }
            if (hp >= whEval) {
                whValid++;
                if (!frames[i].voiced)
                    continue;
                whVoiced++;
                if (fabs(hp_cents((double)frames[i].f0, fC6)) <= 20.0)
                    whInTune++;
            }
        }
        snprintf(what, sizeof(what),
                 "HP6 Atem: frames=%d jump>500=%d | C6: voiced=%d/%d inTune20=%d",
                 breathValid, breathJump, whVoiced, whValid, whInTune);
        hp_check(breathValid > 0, "HP6 Atem-Frames vorhanden");
        hp_check(breathJump == 0, what);
        hp_check(whValid > 0, "HP6 Whistle-Frames vorhanden");
        hp_check(whVoiced >= (int)(0.85 * (double)whValid), what);
        hp_check(whInTune >= (int)(0.90 * (double)whVoiced), what);
    }

    free(x);
    free(frames);
}

int main(void)
{
    printf("WP-86 high-pitch test (synthetic, no datasets/)\n");

    hp1_tones();
    hp1_glide();
    hp2_default_range();
    hp3_vocal_bass_guard();
    hp4_rumble();
    hp5_c6_whistle();
    hp6_breath_then_whistle();

    printf("checks=%d fails=%d\n", g_checks, g_fails);
    if (g_fails != 0) {
        printf("HIGH_PITCH FAIL\n");
        return 1;
    }
    printf("HIGH_PITCH OK\n");
    return 0;
}
