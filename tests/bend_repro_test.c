/*
 * PitchLab - Reproduktion des Pitch-Wheel-Verhaltens (Dokumentations-Punkt D)
 *
 * Prueft die im SIGNAL_PATHS.md als offen notierte Beobachtung, dass das
 * Pitch-Wheel in MIDI_MONO/MIDI_POLY keine hoerbare Verschiebung bewirkt.
 * Nachgebaut wird exakt die Prozessor-Kette:
 *     FactorResolver -> PL_Bend (10 ms) -> Halbton-Offset -> Engine.
 *
 *   M1 MIDI_MONO: Note 69 (Fixed A4) + Bend-Vollausschlag (range 12)
 *      -> Ausgangsfrequenz verdoppelt (220 Hz -> 440 Hz).
 *   P1 MIDI_POLY: globaler Offset 12 Halbtoene (Bend) an der Note
 *      -> Ausgangsfrequenz verdoppelt (220 Hz -> 440 Hz).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_compat.h"
#include "pl_bend.h"
#include "pl_factor_resolver.h"
#include "pl_poly_engine.h"
#include "pitch_shifter_codec.h"

#define SR       ( 48000 )
#define BLK      ( 128 )
#define PI_D     ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

static double cents_between(double a, double b)
{
    if (a <= 0.0 || b <= 0.0)
        return 9999.0;
    return 1200.0 * log(a / b) / log(2.0);
}

/* Frequenz aus Nulldurchgaengen im Fenster [a,b). */
static double freq_in_window(const float* x, long long a, long long b)
{
    long long i;
    double prev = 0.0, firstT = -1.0, lastT = -1.0;
    int count = 0;
    for (i = a; i < b; i++) {
        double cur = (double)x[i];
        if (prev < 0.0 && cur >= 0.0) {
            double frac = (-prev) / (cur - prev);
            double tt = ((double)(i - 1) + frac) / (double)SR;
            if (firstT < 0.0) firstT = tt;
            lastT = tt;
            count++;
        }
        prev = cur;
    }
    if (count > 2 && lastT > firstT)
        return (double)(count - 1) / (lastT - firstT);
    return 0.0;
}

/* ------------------------------------------------------------------ */
/* M1 - MIDI_MONO: FactorResolver + PL_Bend -> Codec                  */
/* ------------------------------------------------------------------ */
static void test_mono(void)
{
    const long long N = 2LL * SR;
    float* in  = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    void* hPS = NULL;
    PL_FactorResolver* r;
    PL_Bend bend;
    PL_MidiInEvent e;
    double ph = 0.0;
    long long i, blk;
    float fBefore, fAfter;
    double semis, freqBefore, freqAfter, err, shift;

    for (i = 0; i < N; i++) {
        ph += 2.0 * PI_D * 220.0 / (double)SR;
        if (ph > 2.0 * PI_D) ph -= 2.0 * PI_D;
        in[i] = (float)(0.5 * sin(ph));
    }

    /* Prozessor-Kette: MIDI_MONO + Fixed A4 (detektionsunabhaengig). */
    r = pl_factor_resolver_create();
    pl_factor_resolver_setSource(r, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(r, PL_REF_FIXED_A4);
    pl_factor_resolver_setFixedReferenceNote(r, 69);
    e.sampleOffset = 0; e.channel = 1; e.velocity = 100; e.value = 0;
    e.type = PL_MIDIIN_NOTE_ON; e.note = 69;
    pl_factor_resolver_handleEvent(r, &e);      /* Faktor 1.0 */

    pl_bend_init(&bend, (double)SR);
    pl_bend_set_range(&bend, 12);
    pl_bend_set_bend14(&bend, 16383);           /* Vollausschlag */
    pl_bend_advance(&bend, SR / 4);             /* 250 ms einschwingen */
    semis = (double)pl_bend_get_semis(&bend);

    fBefore = pl_factor_apply_semitones_offset(
                  pl_factor_resolver_getTargetFactor(r), 0.0f);
    fAfter  = pl_factor_apply_semitones_offset(
                  pl_factor_resolver_getTargetFactor(r), (float)semis);

    pitch_shifter_create(&hPS);
    pitch_shifter_init(hPS, SR);
    pitch_shifter_setNumChannels(hPS, 1);
    pitch_shifter_resetPitchShiftFactor(hPS, fBefore);
    pitch_shifter_initCodec(hPS);

    /* Erste Sekunde ohne Bend, danach Bend-Faktor (Snap pro Block, wie im
       Prozessor bei aktivem Bend). */
    for (blk = 0; blk < N / BLK; blk++) {
        const float* pin[1];
        float* pout[1];
        long long off = blk * BLK;
        pin[0] = in + off;
        pout[0] = out + off;
        if (off >= SR) {
            /* Prozessor: resetPitchShiftFactor(f) bei aktivem Bend. */
            pitch_shifter_resetPitchShiftFactor(hPS, fAfter);
        }
        pitch_shifter_process(hPS, pin, pout, 1, 1, BLK);
    }
    pitch_shifter_destroy(&hPS);

    freqBefore = freq_in_window(out, (long long)(0.4 * SR), (long long)(0.9 * SR));
    freqAfter  = freq_in_window(out, (long long)(1.4 * SR), (long long)(1.9 * SR));
    err   = cents_between(freqAfter, 440.0);
    shift = cents_between(freqAfter, freqBefore);

    {
        char d[260];
        snprintf(d, sizeof(d),
                 "bend=%.2f st: f=%.4f/%.4f, Ausgang %.1f -> %.1f Hz (Soll 440, Fehler %.1f ct)",
                 semis, (double)fBefore, (double)fAfter,
                 freqBefore, freqAfter, err);
        check(fabs(shift - 1200.0) < 20.0 && fabs(err) < 10.0,
              "M1 MIDI_MONO Pitch-Wheel hoerbar", d);
    }

    pl_factor_resolver_destroy(&r);
    free(in);
    free(out);
}

/* ------------------------------------------------------------------ */
/* P1 - MIDI_POLY: globaler Offset (Bend) an der Note                 */
/* ------------------------------------------------------------------ */
static void test_poly(void)
{
    const long long N = 2LL * SR;
    float* in  = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* eng = pl_poly_engine_create();
    double ph = 0.0;
    long long i, blk;
    double freqBefore, freqAfter, err;

    for (i = 0; i < N; i++) {
        ph += 2.0 * PI_D * 220.0 / (double)SR;
        if (ph > 2.0 * PI_D) ph -= 2.0 * PI_D;
        in[i] = (float)(0.5 * sin(ph));
    }

    pl_poly_engine_set_max_voices(eng, 1);       /* eine Note */
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_spread(eng, 0.0f);
    pl_poly_engine_prepare(eng, (double)SR, 1, BLK);
    pl_poly_engine_note_on(eng, 57, 100);        /* A3 = 220 Hz -> Faktor 1.0 */

    for (blk = 0; blk < N / BLK; blk++) {
        const float* pin[1];
        float* pout[1];
        long long off = blk * BLK;
        pin[0] = in + off;
        pout[0] = out + off;
        if (off >= SR) {
            /* Prozessor: Offset (pitchSemitones + Bend) setzen + Snap. */
            pl_poly_engine_set_pitch_offset_semitones(eng, 12.0f);
            pl_poly_engine_snap_factors(eng);
        }
        pl_poly_engine_process(eng, pin, pout, 1, BLK);
    }
    pl_poly_engine_destroy(&eng);

    freqBefore = freq_in_window(out, (long long)(0.5 * SR), (long long)(0.9 * SR));
    freqAfter  = freq_in_window(out, (long long)(1.5 * SR), (long long)(1.9 * SR));
    err = cents_between(freqAfter, 440.0);

    {
        char d[240];
        snprintf(d, sizeof(d),
                 "Note %.1f -> %.1f Hz bei Offset +12 st (Soll 440, Fehler %.1f ct)",
                 freqBefore, freqAfter, err);
        check(fabs(err) < 20.0, "P1 MIDI_POLY Pitch-Wheel hoerbar", d);
    }

    free(in);
    free(out);
}

int main(void)
{
    printf("PitchLab Pitch-Wheel-Reproduktion (SR=%d)\n", SR);
    fflush(stdout);

    test_mono();
    test_poly();

    printf("SUMMARY: %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
