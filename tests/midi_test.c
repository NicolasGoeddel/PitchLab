/*
 * PitchLab - MIDI-Out-Tests M1..M4 (Meilenstein P4)
 *
 * Headless, ohne JUCE.
 *   M1 Note-Erzeugung inkl. Oktavlage
 *   M2 Bend-Genauigkeit (Note + Bend == Eingangsfrequenz, +/-5 cents)
 *   M3 Bend-Range 2 vs. 12 (Skalierung)
 *   M4 Stille/Unvoiced -> nach Hangover Note-Off + Bend-Reset (8192)
 *
 * Zusaetzlich: Latenz-Ring-Selbsttest (Remap bei Delay-Aenderung).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_pitch_detect.h"
#include "pl_midi_out.h"
#include "pl_midi_delay.h"

#define SR       ( 48000 )
#define BLK      ( 256 )
#define PL_PI    ( 3.14159265358979323846 )
#define L2(x)    ( log((double)(x)) / log(2.0) )

static int g_failures = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_failures++;
}

/* Synthetisches Detektionsergebnis aus einer Ziel-Frequenz. */
static void make_result(PL_PitchResult* r, double f, double a4, float conf)
{
    double midiF = 69.0 + 12.0 * L2(f / a4);
    int note = (int)floor(midiF + 0.5);

    memset(r, 0, sizeof(*r));
    r->f0 = (float)f;
    r->f0Fast = (float)f;
    r->confidence = conf;
    r->rms = 0.1f;
    r->voiced = 1;
    r->midiNote = (note >= 0 && note <= 127) ? note : -1;
    r->cents = (float)(100.0 * (midiF - (double)note));
}

/* -------------------------------------------------------------------------- */
/* M1: Note-Erzeugung ueber die volle Kette Detection -> MIDI                  */
/* -------------------------------------------------------------------------- */

static int detect_first_note(double f)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    PL_MidiOut* mo = pl_midi_out_create();
    const long long total = (long long)(0.7 * (double)SR);
    long long s = 0;
    float dt;
    int resultNote = -1;
    float buf[BLK];

    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);
    pl_midi_out_reset(mo);
    pl_midi_out_setBendRange(mo, 2);
    dt = pl_pitch_detect_get_hop_seconds(d);

    while (s < total && resultNote < 0) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        PL_PitchResult res;
        int framePos = 0;
        int i;

        for (i = 0; i < n; i++) {
            double t = (double)(s + i) / (double)SR;
            buf[i] = (float)(0.6 * sin(2.0 * PL_PI * f * t));
        }
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos)) {
            PL_MidiEvent evs[8];
            int cnt = pl_midi_out_process(mo, &res, dt, evs, 8);
            int k;
            for (k = 0; k < cnt; k++)
                if (evs[k].type == PL_MIDI_NOTE_ON) {
                    resultNote = evs[k].note;
                    break;
                }
        }
        s += n;
    }

    pl_midi_out_destroy(&mo);
    pl_pitch_detect_destroy(&d);
    return resultNote;
}

static void test_m1(void)
{
    int n220 = detect_first_note(220.0);
    int n440 = detect_first_note(440.0);
    int n880 = detect_first_note(880.0);
    char detail[180];

    snprintf(detail, sizeof(detail),
             "220 Hz -> %d (Soll 57), 440 Hz -> %d (Soll 69), 880 Hz -> %d (Soll 81)",
             n220, n440, n880);
    check(n220 == 57 && n440 == 69 && n880 == 81, "M1 Note-Erzeugung", detail);
}

/* -------------------------------------------------------------------------- */
/* M2/M3: Bend aus synthetischem f0                                           */
/* -------------------------------------------------------------------------- */

/* Feeds nframes mit fester Ziel-Frequenz. Liefert finalen Bend (oder -1). */
static int run_bend(int bendRange, double f, int nframes)
{
    PL_MidiOut* mo = pl_midi_out_create();
    PL_PitchResult r;
    PL_MidiEvent evs[8];
    int bend = -1;
    int i;

    pl_midi_out_reset(mo);
    pl_midi_out_setA4(mo, 440.0f);
    pl_midi_out_setBendRange(mo, bendRange);
    make_result(&r, f, 440.0, 0.95f);

    for (i = 0; i < nframes; i++) {
        int cnt = pl_midi_out_process(mo, &r, 0.00533f, evs, 8);
        int k;
        for (k = 0; k < cnt; k++)
            if (evs[k].type == PL_MIDI_PITCH_BEND)
                bend = evs[k].bend14;
    }
    if (bend < 0)
        bend = pl_midi_out_getBend14(mo);

    pl_midi_out_destroy(&mo);
    return bend;
}

static void test_m2(void)
{
    const double a4 = 440.0;
    const double input = a4 * pow(2.0, 37.0 / 1200.0);   /* +37 cents */
    int bend = run_bend(2, input, 12);
    int note = 69;
    double noteFreq = a4 * pow(2.0, ((double)note - 69.0) / 12.0);
    double cents = (double)(bend - 8192) * 100.0 * 2.0 / 8192.0;
    double recovered = noteFreq * pow(2.0, cents / 1200.0);
    double errCents = 1200.0 * L2(recovered / input);
    char detail[200];

    snprintf(detail, sizeof(detail),
             "Eingang %.2f Hz, bend14=%d, rekonstruiert %.2f Hz, Fehler %.3f cents",
             input, bend, recovered, errCents);
    check(fabs(errCents) < 5.0, "M2 Bend-Genauigkeit", detail);
}

static void test_m3(void)
{
    const double input = 440.0 * pow(2.0, 30.0 / 1200.0);   /* +30 cents */
    int b2 = run_bend(2, input, 12);
    int b12 = run_bend(12, input, 12);
    int d2 = abs(b2 - 8192);
    int d12 = abs(b12 - 8192);
    double ratio = (d12 > 0) ? (double)d2 / (double)d12 : 0.0;
    char detail[200];

    snprintf(detail, sizeof(detail),
             "delta(range2)=%d, delta(range12)=%d, Verhaeltnis=%.2f (Soll ~6)",
             d2, d12, ratio);
    check(d2 > 0 && d12 > 0 && ratio > 5.5 && ratio < 6.5, "M3 Bend-Range", detail);
}

/* -------------------------------------------------------------------------- */
/* M4: Hangover -> Note-Off + Bend-Reset                                      */
/* -------------------------------------------------------------------------- */

static void test_m4(void)
{
    PL_MidiOut* mo = pl_midi_out_create();
    PL_PitchResult r;
    PL_MidiEvent evs[8];
    int sawNoteOff = 0;
    int i;

    pl_midi_out_reset(mo);
    pl_midi_out_setBendRange(mo, 2);
    make_result(&r, 440.0 * pow(2.0, 40.0 / 1200.0), 440.0, 0.95f);

    /* Note etablieren + Bend setzen. */
    for (i = 0; i < 10; i++)
        pl_midi_out_process(mo, &r, 0.00533f, evs, 8);
    {
        int bendBefore = pl_midi_out_getBend14(mo);

        /* Unvoiced fuer > 150 ms. */
        r.voiced = 0;
        r.midiNote = -1;
        r.f0 = 0.0f;
        r.f0Fast = 0.0f;
        r.confidence = 0.0f;
        for (i = 0; i < 40; i++) {
            int cnt = pl_midi_out_process(mo, &r, 0.00533f, evs, 8);
            int k;
            for (k = 0; k < cnt; k++)
                if (evs[k].type == PL_MIDI_NOTE_OFF)
                    sawNoteOff = 1;
        }

        {
            char detail[200];
            snprintf(detail, sizeof(detail),
                     "bend vorher=%d, Note-Off=%d, bend nachher=%d, activeNote=%d",
                     bendBefore, sawNoteOff, pl_midi_out_getBend14(mo),
                     pl_midi_out_getActiveNote(mo));
            check(sawNoteOff && pl_midi_out_getBend14(mo) == 8192
                  && pl_midi_out_getActiveNote(mo) < 0,
                  "M4 Stille/Unvoiced", detail);
        }
    }

    pl_midi_out_destroy(&mo);
}

/* -------------------------------------------------------------------------- */
/* Latenz-Ring-Selbsttest (Remap ohne Verlust/Duplikat)                       */
/* -------------------------------------------------------------------------- */

static void test_delay(void)
{
    PL_MidiDelay* md = pl_midi_delay_create(64);
    PL_MidiEvent ev;
    PL_MidiEvent out[8];
    int offs[8];
    int n;
    int ok = 1;
    char detail[200];

    memset(&ev, 0, sizeof(ev));
    ev.type = PL_MIDI_NOTE_ON;
    ev.channel = 1;
    ev.note = 60;
    ev.velocity = 100;

    pl_midi_delay_set_delay(md, 3200);
    pl_midi_delay_push(md, 1000, &ev);
    pl_midi_delay_push(md, 1050, &ev);

    /* Noch nicht faellig. */
    n = pl_midi_delay_pop(md, 3000, 512, out, offs, 8);
    if (n != 0) ok = 0;

    /* Delay verkleinern -> beide Events werden ueberfaellig (offset 0),
       aber weder verloren noch dupliziert. */
    pl_midi_delay_set_delay(md, 500);
    n = pl_midi_delay_pop(md, 3000, 512, out, offs, 8);
    if (n != 2) ok = 0;
    if (ok && !(offs[0] == 0 && offs[1] == 0)) ok = 0;

    /* Kein weiterer Event mehr. */
    n = pl_midi_delay_pop(md, 3600, 512, out, offs, 8);
    if (n != 0) ok = 0;

    snprintf(detail, sizeof(detail), "Remap bei Delay-Aenderung: %s", ok ? "ok" : "FEHLER");
    check(ok, "M Delay-Remap", detail);

    pl_midi_delay_destroy(&md);
}

int main(void)
{
    printf("PitchLab MIDI-Out-Tests M1-M4 (SR=%d)\n", SR);
    test_m1();
    test_m2();
    test_m3();
    test_m4();
    test_delay();
    printf("SUMMARY: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
