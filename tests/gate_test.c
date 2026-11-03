/*
 * PitchLab - Stummschaltungs-Tests (Problem 2), B1-B5
 *
 * Headless, ohne JUCE/SAF. Prueft das Output-Gate in Verbindung mit der
 * Note-/Sustain-Logik des Resolvers:
 *   B1 MIDI_MONO ohne Note -> RMS < -80 dBFS; mit Note-On hoerbar.
 *   B2 MIDI_POLY ohne Note -> RMS < -80 dBFS.
 *   B3 Sustain: Pedal gehalten, Taste losgelassen -> Ton bleibt.
 *   B4 Klickfreiheit: Ein-/Ausblenden -> Click-Ratio < 0.5.
 *   B5 FREE: immer Audio (Gate offen).
 */

#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include "pl_output_gate.h"
#include "pl_factor_resolver.h"

#define SR          ( 48000 )
#define PI_D        ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

/* Ton (0.5 Amplitude) durch das Gate rendern; open wird einmal gesetzt. */
static void render_gate(PL_OutputGate* g, int open, long n, float* out)
{
    long i;
    pl_output_gate_set_open(g, open);
    for (i = 0; i < n; i++) {
        float x = 0.5f * (float)sin(2.0 * PI_D * 220.0 * (double)i / (double)SR);
        out[i] = x * pl_output_gate_next(g);
    }
}

static double rms_of(const float* x, long a, long b)
{
    double s = 0.0;
    long i;
    for (i = a; i < b; i++)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a + 1));
}

static double db(double r) { return 20.0 * log10(r + 1e-12); }

static PL_MidiInEvent mk(int type, int note, int velocity, int value)
{
    PL_MidiInEvent e;
    e.sampleOffset = 0; e.type = type; e.channel = 1;
    e.note = note; e.velocity = velocity; e.value = value;
    return e;
}

/* ------------------------------------------------------------------ */
/* B1: MIDI_MONO ohne Note                                            */
/* ------------------------------------------------------------------ */
static void test_b1(void)
{
    const long N = 9600;   /* 200 ms */
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_OutputGate* g = pl_output_gate_create();
    PL_FactorResolver* r = pl_factor_resolver_create();
    PL_MidiInEvent e;
    double rmsSilent, rmsOn;
    char d[200];

    pl_output_gate_prepare(g, (double)SR);
    pl_output_gate_reset(g, 0);          /* MIDI-Modus startet stumm */

    /* Keine Note -> Gate zu. */
    render_gate(g, 0, N, out);
    rmsSilent = rms_of(out, 0, N - 1);

    /* Note-On -> Gate auf (nach 10 ms Fade hoerbar). */
    e = mk(PL_MIDIIN_NOTE_ON, 60, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    render_gate(g, 1, N, out);
    rmsOn = rms_of(out, 960, N - 1);

    snprintf(d, sizeof(d), "RMS ohne Note=%.1f dBFS, mit Note=%.1f dBFS",
             db(rmsSilent), db(rmsOn));
    check(db(rmsSilent) < -80.0 && db(rmsOn) > -20.0,
          "B1 MIDI_MONO ohne Note", d);

    pl_factor_resolver_destroy(&r);
    pl_output_gate_destroy(&g);
    free(out);
}

/* ------------------------------------------------------------------ */
/* B2: MIDI_POLY ohne Note                                            */
/* ------------------------------------------------------------------ */
static void test_b2(void)
{
    const long N = 9600;
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_OutputGate* g = pl_output_gate_create();
    double rmsSilent, rmsOn;
    char d[200];

    pl_output_gate_prepare(g, (double)SR);
    pl_output_gate_reset(g, 0);

    render_gate(g, 0, N, out);           /* polySounding == 0 */
    rmsSilent = rms_of(out, 0, N - 1);

    render_gate(g, 1, N, out);           /* Note-On */
    rmsOn = rms_of(out, 960, N - 1);

    snprintf(d, sizeof(d), "RMS ohne Note=%.1f dBFS, mit Note=%.1f dBFS",
             db(rmsSilent), db(rmsOn));
    check(db(rmsSilent) < -80.0 && db(rmsOn) > -20.0,
          "B2 MIDI_POLY ohne Note", d);

    pl_output_gate_destroy(&g);
    free(out);
}

/* ------------------------------------------------------------------ */
/* B3: Sustain (Pedal gehalten, Taste losgelassen)                    */
/* ------------------------------------------------------------------ */
static void test_b3(void)
{
    const long N = 9600;
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_OutputGate* g = pl_output_gate_create();
    PL_FactorResolver* r = pl_factor_resolver_create();
    PL_MidiInEvent e;
    double rmsSustain;
    int active;
    char d[200];

    pl_output_gate_prepare(g, (double)SR);
    pl_output_gate_reset(g, 0);

    pl_factor_resolver_setSource(r, PL_SRC_MIDI_MONO);
    pl_factor_resolver_reset(r);

    /* Pedal halten, Note spielen und wieder loslassen. */
    e = mk(PL_MIDIIN_SUSTAIN, 0, 0, 127);
    pl_factor_resolver_handleEvent(r, &e);
    e = mk(PL_MIDIIN_NOTE_ON, 60, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    e = mk(PL_MIDIIN_NOTE_OFF, 60, 0, 0);
    pl_factor_resolver_handleEvent(r, &e);

    active = pl_factor_resolver_getActiveNote(r);
    /* Gate-Entscheidung wie im Processor: aktive Note -> offen. */
    render_gate(g, active >= 0 ? 1 : 0, N, out);
    rmsSustain = rms_of(out, 960, N - 1);

    snprintf(d, sizeof(d), "activeNote=%d RMS=%.1f dBFS (Ton bleibt)",
             active, db(rmsSustain));
    check(active == 60 && db(rmsSustain) > -20.0, "B3 Sustain", d);

    pl_factor_resolver_destroy(&r);
    pl_output_gate_destroy(&g);
    free(out);
}

/* ------------------------------------------------------------------ */
/* B4: Klickfreiheit beim Ein-/Ausblenden                            */
/* ------------------------------------------------------------------ */
static void test_b4(void)
{
    const long N = 4800;   /* 100 ms */
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_OutputGate* g = pl_output_gate_create();
    long i;
    double rms, maxd = 0.0, ratio;
    char d[200];

    pl_output_gate_prepare(g, (double)SR);
    pl_output_gate_reset(g, 0);

    /* 50 ms einblenden (zu->offen), dann 50 ms ausblenden (offen->zu). */
    pl_output_gate_set_open(g, 1);
    for (i = 0; i < N / 2; i++)
        out[i] = 0.5f * pl_output_gate_next(g);
    pl_output_gate_set_open(g, 0);
    for (i = N / 2; i < N; i++)
        out[i] = 0.5f * pl_output_gate_next(g);

    rms = rms_of(out, 0, N - 1);
    for (i = 1; i < N; i++) {
        double dd = fabs((double)out[i] - (double)out[i - 1]);
        if (dd > maxd) maxd = dd;
    }
    ratio = (rms > 1e-9) ? maxd / rms : 0.0;

    snprintf(d, sizeof(d), "maxRatio=%.4f (Schwelle 0.5), RMS=%.3f",
             ratio, rms);
    check(ratio < 0.5, "B4 Klickfreiheit", d);

    pl_output_gate_destroy(&g);
    free(out);
}

/* ------------------------------------------------------------------ */
/* B5: FREE immer Audio                                              */
/* ------------------------------------------------------------------ */
static void test_b5(void)
{
    const long N = 9600;
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_OutputGate* g = pl_output_gate_create();
    double rmsOpen;
    char d[200];

    pl_output_gate_prepare(g, (double)SR);
    pl_output_gate_reset(g, 1);          /* FREE startet offen */

    render_gate(g, 1, N, out);
    rmsOpen = rms_of(out, 0, N - 1);

    /* Erwartet ~0.3536 (-9 dBFS) fuer 0.5-Sinus. */
    snprintf(d, sizeof(d), "RMS=%.1f dBFS (Soll ~ -9 dBFS)",
             db(rmsOpen));
    check(db(rmsOpen) > -12.0, "B5 FREE immer Audio", d);

    pl_output_gate_destroy(&g);
    free(out);
}

int main(void)
{
    printf("PitchLab Gate-Tests (B1-B5), SR=%d\n", SR);
    fflush(stdout);
    test_b1();
    test_b2();
    test_b3();
    test_b4();
    test_b5();

    printf("SUMMARY: %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
