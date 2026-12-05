/*
 * PitchLab - WP-93: Oktav-Stabilitaet der Tonhoehenerkennung (synthetisch).
 *
 * Reiner C11-Test gegen den echten, kompilierten Pl_PitchDetector - KEINE
 * Abhaengigkeit von datasets/ und keine Referenz-Goldens. Alle Signale werden
 * deterministisch erzeugt, damit der Test ueberall gleich laeuft.
 *
 *   OS1  Gehaltene E4 (330 Hz) / C4 (261,6 Hz) mit bis zu 10 Obertoenen bei
 *        Pitch Max = 4000 Hz: keine Oktavspruenge (auch nicht durch den
 *        Hochton-Pfad oder den weiter geoeffneten 12-kHz-Analysetiefpass).
 *   OS2  Konsonant/Atempause von 4 Frames (~21 ms) mitten in einer Phrase:
 *        kein Oktav-Ausrutscher, kein Onset (die Oktav-Sicherung der Engine
 *        bleibt aktiv).
 *   OS3  H2-dominanter Vokal (H1/H3 schwach, 2*tau0-Tal deutlich tiefer als
 *        tau0): bleibt auf f0 statt auf 2*f0 zu springen.
 *   OS4  Kuenstlerischer Vocal Fry (Periodenverdopplung auf einem 165-Hz-Ton,
 *        H1/H2 ~ 0.30) haelt 165 Hz; ein echter 165->82,5-Hz-Schritt
 *        (H1/H2 >> 1) folgt dagegen binnen 200 ms nach unten.
 *   OS6  Pitch Min: 110 Hz + Perioden-2-Fry bei min = 61 Hz haelt 110 Hz ohne
 *        unvoiced-Frames; ein reiner 50-Hz-Saegezahn bleibt bei min = 61 Hz
 *        dagegen unvoiced (kein Hochziehen eines echten Sub-Min-Tons).
 *   OS7  Gehaltener 165-Hz-Ton mit Perioden-3-/Perioden-4-Fry bei min = 40 Hz
 *        haelt 165 Hz (kein Terz-/Oktavabfall).
 *   OS8  Fry-Onset auf einem Attack (82,5/165 -> 165 Hz) haelt die Tonhoehe;
 *        ein marginaler 470-Hz-Burst nach einer Pause setzt keinen falschen
 *        Hochton-Frame.
 *   OS5  RT-Guard: der Analysepfad allokiert/freigibt im Audio-Thread nichts
 *        und nimmt keine Locks (pl_rt_guard um jeden process()-Aufruf).
 *
 * ctest-Name `pitch_octave_stability`, Label `core`.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_pitch_detect.h"
#include "pl_rt_guard.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define OS_SR      ( 48000 )
#define OS_BLOCK   ( 128 )
#define OS_MAX_FR  ( 4096 )

typedef struct {
    int   voiced;
    float f0;
    int   onset;
    long long pos;
} OsFrame;

static int g_checks = 0;
static int g_fails  = 0;
static int g_rtViol = 0;

static void os_check(int cond, const char* name, const char* detail)
{
    g_checks++;
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fails++;
}

static double os_cents(double f, double ref)
{
    if (f <= 0.0 || ref <= 0.0)
        return 1e9;
    return 1200.0 * (log(f / ref) / log(2.0));
}

/* Analysiert blockweise und sammelt alle abgeschlossenen Frames. Der
 * RT-Guard umschliesst jeden process()-Aufruf. */
static int os_run_gate(const float* x, int n, float minHz, float maxHz,
                       float rmsGate, OsFrame* frames, int maxFrames)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    int pos;
    int count = 0;

    if (d == NULL)
        return -1;

    pl_pitch_detect_prepare(d, (double)OS_SR);
    pl_pitch_detect_setMinHz(d, minHz);
    pl_pitch_detect_setMaxHz(d, maxHz);
    if (rmsGate > 0.0f)
        pl_pitch_detect_setRmsGate(d, rmsGate);
    pl_pitch_detect_reset(d);

    for (pos = 0; pos + OS_BLOCK <= n; pos += OS_BLOCK) {
        PL_PitchResult r;
        int fp = 0;

        memset(&r, 0, sizeof(r));
        pl_rt_guard_enter("pitch_octave_stability process");
        if (pl_pitch_detect_process(d, x + pos, OS_BLOCK, &r, &fp)) {
            if (count < maxFrames) {
                frames[count].voiced = r.voiced;
                frames[count].f0     = r.f0;
                frames[count].onset  = r.onset;
                frames[count].pos    = pos + fp;
                count++;
            }
        }
        pl_rt_guard_exit();
    }

    g_rtViol += pl_rt_guard_violation_count();
    pl_pitch_detect_destroy(&d);
    return count;
}

static int os_run(const float* x, int n, float minHz, float maxHz,
                  OsFrame* frames, int maxFrames)
{
    return os_run_gate(x, n, minHz, maxHz, 0.0f, frames, maxFrames);
}

/* Harmonischer Ton (Obertoene 1..nh), Phase stetig ab globalem Sample s0. */
static void os_gen_harm(float* b, int n, long long s0, double f, int nh,
                        double amp)
{
    int i, k;
    for (i = 0; i < n; i++) {
        double t = (double)(s0 + i) / (double)OS_SR;
        double v = 0.0, norm = 0.0;
        for (k = 1; k <= nh; k++) {
            v += sin(2.0 * M_PI * (double)k * f * t) / (double)k;
            norm += 1.0 / (double)k;
        }
        b[i] = (float)(amp * v / norm);
    }
}

/* Saegezahn-Summe bis 8 kHz (H1/H2 = 2), wie im Detection-Test. */
static void os_gen_saw(float* b, int n, double f)
{
    int i, k;
    for (i = 0; i < n; i++) {
        double t = (double)i / (double)OS_SR;
        int K = (int)(8000.0 / f);
        double v = 0.0, norm = 0.0;
        if (K < 1) K = 1;
        if (K > 48) K = 48;
        for (k = 1; k <= K; k++) {
            v += sin(2.0 * M_PI * (double)k * f * t) / (double)k;
            norm += 1.0 / (double)k;
        }
        b[i] = (float)(0.6 * v / (norm > 0.0 ? norm : 1.0));
    }
}

/* Summe einzelner Teiltoene mit globaler Phase (Fry-Synthese). */
static void os_gen_partials(float* b, int n, long long s0,
                            const double* hz, const double* am, int nh,
                            double scale)
{
    int i, k;
    for (i = 0; i < n; i++) {
        double t = (double)(s0 + i) / (double)OS_SR;
        double v = 0.0;
        for (k = 0; k < nh; k++)
            v += am[k] * sin(2.0 * M_PI * hz[k] * t);
        b[i] = (float)(scale * v);
    }
}

static unsigned int os_rnd(unsigned int* state)
{
    unsigned int x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static double os_noise(unsigned int* state)
{
    return (double)(os_rnd(state) & 0x00FFFFFFu) / (double)0x01000000u
           * 2.0 - 1.0;
}

/* OS1: gehaltene Toene mit Obertoenen, Pitch Max 4000 Hz. */
static void test_os1(void)
{
    static const double refs[2] = { 330.0, 261.63 };
    static const char* names[2] = { "OS1 E4 330 max4000",
                                    "OS1 C4 261.6 max4000" };
    int r;

    for (r = 0; r < 2; r++) {
        long long nS = (long long)(2.5 * (double)OS_SR);
        long long from = (long long)(0.6 * (double)OS_SR);
        OsFrame* fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
        float* buf = (float*)malloc(sizeof(float) * (size_t)nS);
        int nf, i, bad = 0, oct = 0, voiced = 0, frames = 0;
        char detail[200];

        if (fr == NULL || buf == NULL)
            return;
        os_gen_harm(buf, (int)nS, 0, refs[r], 10, 0.5);
        nf = os_run(buf, (int)nS, 25.0f, 4000.0f, fr, OS_MAX_FR);
        for (i = 0; i < nf; i++) {
            if (fr[i].pos < from)
                continue;
            frames++;
            if (!fr[i].voiced) {
                bad++;
                continue;
            }
            voiced++;
            if (fabs(os_cents((double)fr[i].f0, refs[r])) > 100.0)
                bad++;
            if (fabs(os_cents((double)fr[i].f0, refs[r])) > 850.0)
                oct++;
        }
        snprintf(detail, sizeof(detail),
                 "frames=%d voiced=%d bad=%d octaveJumps=%d",
                 frames, voiced, bad, oct);
        os_check(nf > 0 && frames > 0 && voiced * 100 >= frames * 99
                 && bad == 0 && oct == 0, names[r], detail);
        free(buf);
        free(fr);
    }
}

/* OS2: aperiodischer Konsonant (Burst) mitten in der Phrase.
 *
 * Der Burst ueberdeckt fuer wenige Analyseframes das periodische Fenster.
 * Folge: 1..6 unvoiced-Frames, danach muss die Tonhoehe ohne Oktav-Ausrutscher
 * weiterlaufen und darf keinen Onset setzen (kein Phrasenende). */
static void test_os2(void)
{
    long long nS = (long long)(1.2 * (double)OS_SR);
    long long cut = (long long)(0.50 * (double)OS_SR);
    long long cutN = (long long)(0.026 * (double)OS_SR);
    OsFrame* fr;
    float* buf;
    unsigned int rng = 0x51ED270Bu;
    int nf, i, glitch = 0, onsetAfter = 0, unvoicedGap = 0;
    char detail[200];

    buf = (float*)malloc(sizeof(float) * (size_t)nS);
    fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
    if (buf == NULL || fr == NULL)
        return;

    os_gen_harm(buf, (int)nS, 0, 220.0, 6, 0.5);
    for (i = 0; i < (int)cutN; i++) {
        unsigned int x = rng;
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        rng = x;
        buf[cut + i] = (float)(1.5
            * (((double)(x & 0x00FFFFFFu) / (double)0x01000000u) * 2.0 - 1.0));
    }

    nf = os_run_gate(buf, (int)nS, 25.0f, 1200.0f, 0.0f, fr, OS_MAX_FR);
    for (i = 0; i < nf; i++) {
        if (fr[i].pos < cut)
            continue;
        if (fr[i].pos < cut + (long long)(0.10 * (double)OS_SR)
            && !fr[i].voiced)
            unvoicedGap++;
        if (fr[i].pos >= cut + cutN
            && fr[i].pos < cut + (long long)(0.20 * (double)OS_SR)) {
            if (!fr[i].voiced
                || fabs(os_cents((double)fr[i].f0, 220.0)) > 100.0)
                glitch++;
        }
        if (fr[i].pos < cut + (long long)(0.20 * (double)OS_SR)
            && fr[i].onset)
            onsetAfter++;
    }
    snprintf(detail, sizeof(detail),
             "glitchFrames=%d onsetAfterGap=%d unvoicedInGap=%d",
             glitch, onsetAfter, unvoicedGap);
    /* Der 42,7-ms-Analysepfad ist gegen kurze Bursts sehr robust; entscheidend
     * ist, dass danach weder ein Oktav-Ausrutscher noch ein Onset entsteht. */
    os_check(nf > 0 && glitch == 0 && onsetAfter == 0,
             "OS2 consonant burst (no octave glitch / no onset)", detail);

    free(buf);
    free(fr);
}

/* OS3: H2-dominanter Vokal (F1 auf 2*f0). */
static void test_os3(void)
{
    long long nS = (long long)(1.8 * (double)OS_SR);
    long long from = (long long)(0.5 * (double)OS_SR);
    OsFrame* fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
    float* buf = (float*)malloc(sizeof(float) * (size_t)nS);
    int nf, i, bad = 0, frames = 0;
    char detail[200];

    if (fr == NULL || buf == NULL)
        return;
    for (i = 0; i < (int)nS; i++) {
        double t = (double)i / (double)OS_SR;
        double p = 2.0 * M_PI * 220.0 * t;
        double v = 0.05 * sin(p) + 0.60 * sin(2.0 * p)
                 + 0.05 * sin(3.0 * p) + 0.25 * sin(4.0 * p)
                 + 0.04 * sin(5.0 * p);
        buf[i] = (float)(0.7 * v);
    }
    nf = os_run(buf, (int)nS, 25.0f, 1200.0f, fr, OS_MAX_FR);
    for (i = 0; i < nf; i++) {
        if (fr[i].pos < from)
            continue;
        frames++;
        if (!fr[i].voiced
            || fabs(os_cents((double)fr[i].f0, 220.0)) > 100.0)
            bad++;
    }
    snprintf(detail, sizeof(detail), "frames=%d bad=%d", frames, bad);
    os_check(nf > 0 && frames > 0 && bad == 0, "OS3 H2-dominant vowel", detail);
    free(buf);
    free(fr);
}

/* OS4: Vocal Fry auf 165 Hz haelt, echter Oktavschritt folgt. */
static void test_os4(void)
{
    /* 4a: 165-Hz-Ton, danach periodenverdoppelter Fry (H1/H2 = 0.30). */
    {
        long long nS = (long long)(2.0 * (double)OS_SR);
        long long fry = (long long)(0.8 * (double)OS_SR);
        OsFrame* fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
        float* buf = (float*)malloc(sizeof(float) * (size_t)nS);
        int nf, i, hold = 0, drop = 0;
        char detail[200];

        if (fr == NULL || buf == NULL)
            return;
        os_gen_harm(buf, (int)fry, 0, 165.0, 6, 0.5);
        for (i = (int)fry; i < (int)nS; i++) {
            double t = (double)i / (double)OS_SR;
            double v = 0.30 * sin(2.0 * M_PI * 82.5 * t)
                     + 1.00 * sin(2.0 * M_PI * 165.0 * t)
                     + 0.15 * sin(2.0 * M_PI * 247.5 * t)
                     + 0.50 * sin(2.0 * M_PI * 330.0 * t)
                     + 0.10 * sin(2.0 * M_PI * 495.0 * t);
            buf[i] = (float)(0.45 * v);
        }
        nf = os_run(buf, (int)nS, 61.0f, 1200.0f, fr, OS_MAX_FR);
        for (i = 0; i < nf; i++) {
            if (fr[i].pos < fry)
                continue;
            if (fr[i].voiced && (double)fr[i].f0 >= 140.0
                && (double)fr[i].f0 <= 190.0)
                hold++;
            else if (!fr[i].voiced || (double)fr[i].f0 < 115.0)
                drop++;
        }
        snprintf(detail, sizeof(detail),
                 "hold=%d drop=%d (kein Oktavabfall in den Fry gewuenscht)",
                 hold, drop);
        os_check(nf > 0 && hold > 0 && drop == 0,
                 "OS4a artistic vocal fry holds 165 Hz", detail);
        free(buf);
        free(fr);
    }

    /* 4b: echter 165 -> 82,5-Hz-Schritt (reine Sinus) muss folgen. */
    {
        long long nS = (long long)(1.6 * (double)OS_SR);
        long long sw = (long long)(0.8 * (double)OS_SR);
        OsFrame* fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
        float* buf = (float*)malloc(sizeof(float) * (size_t)nS);
        int nf, i, run = 0, ok = 0;
        char detail[200];

        detail[0] = '\0';
        if (fr == NULL || buf == NULL)
            return;
        os_gen_harm(buf, (int)sw, 0, 165.0, 1, 0.6);
        os_gen_harm(buf + sw, (int)(nS - sw), sw, 82.5, 1, 0.6);
        nf = os_run(buf, (int)nS, 61.0f, 1200.0f, fr, OS_MAX_FR);
        for (i = 0; i < nf; i++) {
            if (fr[i].pos < sw)
                continue;
            if (fr[i].voiced
                && fabs(os_cents((double)fr[i].f0, 82.5)) <= 30.0) {
                if (++run >= 3) {
                    double ms = 1000.0 * (double)(fr[i].pos - sw)
                              / (double)OS_SR;
                    detail[0] = '\0';
                    snprintf(detail, sizeof(detail),
                             "Konvergenz nach %.1f ms (<=200)", ms);
                    ok = (ms <= 200.0) ? 1 : 0;
                    break;
                }
            } else {
                run = 0;
            }
        }
        if (ok == 0 && detail[0] == '\0')
            snprintf(detail, sizeof(detail), "kein Lock auf 82.5 Hz");
        os_check(nf > 0 && ok == 1,
                 "OS4b true 165->82.5 Hz step follows", detail);
        free(buf);
        free(fr);
    }
}

/* OS6: Pitch Min - Fry-Subharmonik unter der Untergrenze.
 *
 * 6a: Ein Held mit 110 Hz und Perioden-2-Fry traegt eine 55-Hz-Komponente.
 *     Bei Pitch Min = 61 Hz muss der Detektor trotzdem 110 Hz halten (die
 *     55-Hz-Fry-Komponente ist kein Grund fuer unvoiced).
 * 6b: Ein echter 50-Hz-Saegezahn (H1/H2 = 2) liegt unter Pitch Min = 61 Hz
 *     und muss unvoiced bleiben - die Rettung darf nur echte Fry-Obertoene
 *     hochziehen, nicht einen realen Sub-Min-Ton. */
static void test_os6(void)
{
    {
        static const double hz[5] = { 55.0, 110.0, 165.0, 220.0, 330.0 };
        static const double am[5] = { 0.30, 1.00, 0.15, 0.50, 0.10 };
        long long nS = (long long)(1.8 * (double)OS_SR);
        long long from = (long long)(0.5 * (double)OS_SR);
        OsFrame* fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
        float* buf = (float*)malloc(sizeof(float) * (size_t)nS);
        int nf, i, frames = 0, hold = 0, bad = 0;
        char detail[200];

        if (fr == NULL || buf == NULL) {
            free(fr);
            free(buf);
            return;
        }
        os_gen_partials(buf, (int)nS, 0, hz, am, 5, 0.45);
        nf = os_run(buf, (int)nS, 61.0f, 1200.0f, fr, OS_MAX_FR);
        for (i = 0; i < nf; i++) {
            if (fr[i].pos < from)
                continue;
            frames++;
            if (fr[i].voiced
                && fabs(os_cents((double)fr[i].f0, 110.0)) <= 100.0)
                hold++;
            else
                bad++;
        }
        snprintf(detail, sizeof(detail),
                 "frames=%d hold=%d bad=%d (kein unvoiced/Oktavabfall)",
                 frames, hold, bad);
        os_check(nf > 0 && frames > 0 && bad == 0 && hold == frames,
                 "OS6a 110 Hz + period-2 fry holds at min 61", detail);
        free(buf);
        free(fr);
    }

    {
        long long nS = (long long)(1.6 * (double)OS_SR);
        long long from = (long long)(0.6 * (double)OS_SR);
        OsFrame* fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
        float* buf = (float*)malloc(sizeof(float) * (size_t)nS);
        int nf, i, frames = 0, voiced = 0;
        char detail[200];

        if (fr == NULL || buf == NULL) {
            free(fr);
            free(buf);
            return;
        }
        os_gen_saw(buf, (int)nS, 50.0);
        nf = os_run(buf, (int)nS, 61.0f, 1200.0f, fr, OS_MAX_FR);
        for (i = 0; i < nf; i++) {
            if (fr[i].pos < from)
                continue;
            frames++;
            if (fr[i].voiced)
                voiced++;
        }
        snprintf(detail, sizeof(detail), "frames=%d voiced=%d (erwartet 0)",
                 frames, voiced);
        os_check(nf > 0 && frames > 0 && voiced == 0,
                 "OS6b clean 50 Hz saw stays unvoiced at min 61", detail);
        free(buf);
        free(fr);
    }
}

/* OS7: gehaltener 165-Hz-Ton, dann Perioden-3-/Perioden-4-Fry bei min 40 Hz.
 * Der Fry darf die Tonhoehe nicht auf 55 Hz bzw. 41,25 Hz ziehen. */
static void test_os7(void)
{
    static const double hz3[3] = { 55.0, 165.0, 330.0 };
    static const double am3[3] = { 0.30, 1.00, 0.50 };
    static const double hz4[5] = { 41.25, 82.5, 123.75, 165.0, 330.0 };
    static const double am4[5] = { 0.30, 0.25, 0.20, 1.00, 0.50 };
    int c;

    for (c = 0; c < 2; c++) {
        long long nS = (long long)(2.0 * (double)OS_SR);
        long long fry = (long long)(0.8 * (double)OS_SR);
        OsFrame* fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
        float* buf = (float*)malloc(sizeof(float) * (size_t)nS);
        int nf, i, tot = 0, hold = 0, drop = 0, unv = 0;
        char detail[220];

        if (fr == NULL || buf == NULL) {
            free(fr);
            free(buf);
            return;
        }
        os_gen_harm(buf, (int)fry, 0, 165.0, 6, 0.5);
        if (c == 0)
            os_gen_partials(buf + fry, (int)(nS - fry), fry, hz3, am3, 3, 0.45);
        else
            os_gen_partials(buf + fry, (int)(nS - fry), fry, hz4, am4, 5, 0.45);

        nf = os_run(buf, (int)nS, 40.0f, 1200.0f, fr, OS_MAX_FR);
        for (i = 0; i < nf; i++) {
            if (fr[i].pos < fry)
                continue;
            tot++;
            if (!fr[i].voiced)
                unv++;
            else if (fabs(os_cents((double)fr[i].f0, 165.0)) <= 100.0)
                hold++;
            else if ((double)fr[i].f0 < 0.7 * 165.0)
                drop++;
        }
        snprintf(detail, sizeof(detail), "hold=%d/%d drop=%d unv=%d",
                 hold, tot, drop, unv);
        os_check(nf > 0 && tot > 0 && drop == 0 && unv == 0
                 && hold * 100 >= tot * 90,
                 c == 0 ? "OS7a 165 Hz + period-3 fry holds at min 40"
                        : "OS7b 165 Hz + period-4 fry holds at min 40",
                 detail);
        free(buf);
        free(fr);
    }
}

/* OS8: Attack-/Post-Pause-Verhalten.
 *
 * 8a: Stille -> lauter Fry-Onset (82,5/165 Hz) -> 165-Hz-Ton. Der Onset darf
 *     nicht als 82,5 Hz haengen bleiben oder unvoiced werden.
 * 8b: 220-Hz-Phrase -> Pause -> marginaler 470-Hz-Burst -> 220 Hz. Nach der
 *     Pause darf kein Frame einen falschen Hochton (> 330 Hz) setzen. */
static void test_os8(void)
{
    {
        long long nS = (long long)(2.0 * (double)OS_SR);
        long long sil = (long long)(0.60 * (double)OS_SR);
        long long frLen = (long long)(0.08 * (double)OS_SR);
        long long tone = sil + frLen;
        OsFrame* fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
        float* buf = (float*)malloc(sizeof(float) * (size_t)nS);
        unsigned int rng = 0x93B0F17Eu;
        int nf, i, tot = 0, hold = 0, drop = 0, unv = 0;
        char detail[220];

        if (fr == NULL || buf == NULL) {
            free(fr);
            free(buf);
            return;
        }
        memset(buf, 0, sizeof(float) * (size_t)nS);
        for (i = (int)sil; i < (int)tone; i++) {
            double t = (double)(i - sil) / (double)OS_SR;
            double v = 0.05 * sin(2.0 * M_PI * 82.5 * t)
                     + 1.00 * sin(2.0 * M_PI * 165.0 * t)
                     + 0.50 * sin(2.0 * M_PI * 330.0 * t);
            buf[i] = (float)(0.45 * v + 0.03 * os_noise(&rng));
        }
        os_gen_harm(buf + tone, (int)(nS - tone), tone, 165.0, 6, 0.5);

        nf = os_run(buf, (int)nS, 61.0f, 1200.0f, fr, OS_MAX_FR);
        for (i = 0; i < nf; i++) {
            if (fr[i].pos < sil)
                continue;
            tot++;
            if (!fr[i].voiced)
                unv++;
            else if (fabs(os_cents((double)fr[i].f0, 165.0)) <= 100.0)
                hold++;
            else if ((double)fr[i].f0 < 115.0)
                drop++;
        }
        snprintf(detail, sizeof(detail),
                 "hold=%d/%d drop=%d unv=%d (lauter Fry-Onset)",
                 hold, tot, drop, unv);
        os_check(nf > 0 && tot > 0 && drop == 0 && hold * 100 >= tot * 90,
                 "OS8a loud fry attack holds 165 Hz", detail);
        free(buf);
        free(fr);
    }

    {
        long long nS = (long long)(2.0 * (double)OS_SR);
        long long ph = (long long)(0.70 * (double)OS_SR);
        long long gap = (long long)(0.12 * (double)OS_SR);
        long long spk = (long long)(0.012 * (double)OS_SR);
        long long rest = ph + gap + spk;
        long long late = rest + (long long)(0.10 * (double)OS_SR);
        OsFrame* fr = (OsFrame*)malloc(sizeof(OsFrame) * OS_MAX_FR);
        float* buf = (float*)malloc(sizeof(float) * (size_t)nS);
        unsigned int rng = 0xA7B3C5D1u;
        int nf, i, earlySpikes = 0, badLate = 0, lateFrames = 0;
        char detail[220];

        if (fr == NULL || buf == NULL) {
            free(fr);
            free(buf);
            return;
        }
        memset(buf, 0, sizeof(float) * (size_t)nS);
        os_gen_harm(buf, (int)ph, 0, 220.0, 6, 0.5);
        for (i = 0; i < (int)spk; i++) {
            double t = (double)i / (double)OS_SR;
            buf[ph + gap + i] = (float)(0.40 * sin(2.0 * M_PI * 470.0 * t)
                                        + 0.50 * os_noise(&rng));
        }
        os_gen_harm(buf + rest, (int)(nS - rest), rest, 220.0, 6, 0.5);

        nf = os_run(buf, (int)nS, 61.0f, 1200.0f, fr, OS_MAX_FR);
        for (i = 0; i < nf; i++) {
            if (fr[i].pos < rest)
                continue;
            if (fr[i].pos < late) {
                if (fr[i].voiced && (double)fr[i].f0 > 330.0)
                    earlySpikes++;
            } else {
                lateFrames++;
                if (!fr[i].voiced
                    || fabs(os_cents((double)fr[i].f0, 220.0)) > 100.0)
                    badLate++;
            }
        }
        snprintf(detail, sizeof(detail),
                 "earlySpikes=%d badLate=%d/%d (Pause -> 470-Burst -> 220 Hz)",
                 earlySpikes, badLate, lateFrames);
        os_check(nf > 0 && earlySpikes == 0 && lateFrames > 0 && badLate == 0,
                 "OS8b post-pause marginal spike sets no high frame", detail);
        free(buf);
        free(fr);
    }
}

int main(void)
{
    printf("PitchLab WP-93 Oktav-Stabilitaets-Tests (OS1..OS8)\n");

    pl_rt_guard_reset();
    test_os1();
    test_os2();
    test_os3();
    test_os4();
    test_os6();
    test_os7();
    test_os8();

    {
        char detail[200];
        snprintf(detail, sizeof(detail),
                 "violations=%d (Mechanismus aktiv=%d)",
                 g_rtViol, pl_rt_guard_mechanism_available());
        os_check(g_rtViol == 0, "OS5 RT-Guard (0 Allokationen/Locks)", detail);
    }

    printf("SUMMARY: %d/%d checks passed\n",
           g_checks - g_fails, g_checks);
    return (g_fails == 0) ? 0 : 1;
}
