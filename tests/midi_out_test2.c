/*
 * PitchLab - MIDI-Out Tests N1..N7 (Note-Off-Garantie + Velocity)
 *
 * Headless, ohne JUCE. Reine C-Ebene (pl_midi_out / pl_midi_delay).
 *
 *   N1 Note-Off-Bilanz ueber 60 s (Tonleiter, Legato, Oktavspruenge, Stille)
 *   N2 Delay-Ueberlast (Ring voll -> keine verlorenen Note-Offs)
 *   N3 Latenzaenderung (FFT-Wechsel) waehrend gehaltener Note
 *   N4 Panik (All-Notes-Off + Bend 8192)
 *   N5 Velocity-Kurve (dBFS -> 1..127, Monotonie, unter Floor kein Note-On)
 *   N6 Velocity-Stabilitaet (konstanter Pegel -> genau ein Note-On)
 *   N7 Note-On mit Velocity 0 == Note-Off
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_pitch_detect.h"
#include "pl_midi_out.h"
#include "pl_midi_delay.h"

#define SR          ( 48000 )
#define PL_PI       ( 3.14159265358979323846 )
#define HOP_DT      ( 0.005333f )   /* ~64 Samples @12 kHz Analyse-Hop */

static int g_failures = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_failures++;
}

static double note_freq(int midiNote)
{
    return 440.0 * pow(2.0, ((double)midiNote - 69.0) / 12.0);
}

static double db_to_rms(double db)
{
    return pow(10.0, db / 20.0);
}

/* Voiced-Ergebnis fuer eine explizite Note. */
static void make_note(PL_PitchResult* r, int midiNote, float conf, float rms)
{
    double f = note_freq(midiNote);
    memset(r, 0, sizeof(*r));
    r->f0 = (float)f;
    r->f0Fast = (float)f;
    r->confidence = conf;
    r->rms = rms;
    r->voiced = 1;
    r->midiNote = midiNote;
    r->cents = 0.0f;
}

static void make_silence(PL_PitchResult* r)
{
    memset(r, 0, sizeof(*r));
    r->voiced = 0;
    r->midiNote = -1;
    r->f0 = 0.0f;
    r->f0Fast = 0.0f;
    r->confidence = 0.0f;
    r->rms = 0.0f;
}

/* Note-Bilanz-Akkumulator. */
typedef struct {
    int open[128];      /* offene Note-Ons pro Note */
    int totalOn;
    int totalOff;
    int everNegative;   /* Note-Off ohne vorheriges Note-On (Duplikat) */
} NoteBalance;

static void balance_reset(NoteBalance* b)
{
    memset(b, 0, sizeof(*b));
}

static void balance_apply(NoteBalance* b, const PL_MidiEvent* ev)
{
    const int t = pl_midi_event_effective_type(ev);
    if (t == PL_MIDI_NOTE_ON) {
        if (ev->note >= 0 && ev->note < 128)
            b->open[ev->note]++;
        b->totalOn++;
    } else if (t == PL_MIDI_NOTE_OFF) {
        if (ev->note >= 0 && ev->note < 128) {
            b->open[ev->note]--;
            if (b->open[ev->note] < 0)
                b->everNegative = 1;
        }
        b->totalOff++;
    }
}

static int balance_all_closed(const NoteBalance* b)
{
    int i;
    for (i = 0; i < 128; i++)
        if (b->open[i] != 0)
            return 0;
    return 1;
}

/* --------------------------------------------------------------------- */
/* N1: 60 s Note-Off-Bilanz                                              */
/* --------------------------------------------------------------------- */
static void test_n1(void)
{
    PL_MidiOut* mo = pl_midi_out_create();
    PL_PitchResult r;
    PL_MidiEvent evs[8];
    NoteBalance bal;
    const int notes[] = { 60, 62, 64, 65, 67, 69, 71, 72,
                          48, 60, 72, 84, 55, 67, 79, 36, 84, 52 };
    const int nNotes = (int)(sizeof(notes) / sizeof(notes[0]));
    const long totalFrames = (long)(60.0 / (double)HOP_DT);
    long fi = 0;
    int cursor = 0;
    char detail[200];

    if (mo == NULL) { check(0, "N1 Note-Off-Bilanz", "create fehlgeschlagen"); return; }

    pl_midi_out_reset(mo);
    pl_midi_out_setBendRange(mo, 2);
    pl_midi_out_setVelocityFloorDb(mo, -90.0f);   /* Pegel soll nie gaten */
    pl_midi_out_setVelocityCeilingDb(mo, -6.0f);
    balance_reset(&bal);

    while (fi < totalFrames) {
        const int note = notes[cursor % nNotes];
        const int hold = 4 + (cursor % 3);        /* 4..6 Frames je Note */
        int h, k;

        make_note(&r, note, 0.95f, 0.2f);
        for (h = 0; h < hold && fi < totalFrames; h++, fi++) {
            const int cnt = pl_midi_out_process(mo, &r, HOP_DT, evs, 8);
            for (k = 0; k < cnt; k++)
                balance_apply(&bal, &evs[k]);
        }

        /* Alle 4 Noten eine Stille > Hangover (150 ms). */
        if ((cursor % 4) == 3) {
            int s;
            make_silence(&r);
            for (s = 0; s < 40 && fi < totalFrames; s++, fi++) {
                const int cnt = pl_midi_out_process(mo, &r, HOP_DT, evs, 8);
                for (k = 0; k < cnt; k++)
                    balance_apply(&bal, &evs[k]);
            }
        }
        cursor++;
    }

    /* Nachlauf: letzte Note sicher beenden. */
    {
        int s, k;
        make_silence(&r);
        for (s = 0; s < 80; s++) {
            const int cnt = pl_midi_out_process(mo, &r, HOP_DT, evs, 8);
            for (k = 0; k < cnt; k++)
                balance_apply(&bal, &evs[k]);
        }
    }

    {
        const int ok = (bal.totalOn > 0)
                    && (bal.totalOn == bal.totalOff)
                    && balance_all_closed(&bal)
                    && (bal.everNegative == 0);
        snprintf(detail, sizeof(detail),
                 "Note-Ons=%d, Note-Offs=%d, offene Noten=%s, Duplikate=%s",
                 bal.totalOn, bal.totalOff,
                 balance_all_closed(&bal) ? "0" : ">0",
                 bal.everNegative ? "ja" : "nein");
        check(ok, "N1 Note-Off-Bilanz (60 s)", detail);
    }

    pl_midi_out_destroy(&mo);
}

/* --------------------------------------------------------------------- */
/* N2: Delay-Ueberlast                                                  */
/* --------------------------------------------------------------------- */
static void test_n2(void)
{
    PL_MidiDelay* md = pl_midi_delay_create(8);   /* klein -> Ueberlauf provoziert */
    PL_MidiEvent ev;
    PL_MidiEvent out[64];
    int offs[64];
    NoteBalance bal;
    int i, n;
    char detail[200];

    if (md == NULL) { check(0, "N2 Delay-Ueberlast", "create fehlgeschlagen"); return; }

    pl_midi_delay_clear(md);
    pl_midi_delay_set_delay(md, 0);   /* sofort lieferbar */
    balance_reset(&bal);

    /* 20 komplette Paare (Note-On + Note-Off) in einem "Block" einreihen. */
    for (i = 0; i < 20; i++) {
        const int note = 40 + i;
        memset(&ev, 0, sizeof ev);
        ev.channel = 1;
        ev.type = PL_MIDI_NOTE_ON; ev.note = note; ev.velocity = 100;
        (void)pl_midi_delay_push(md, (long long)(i * 2), &ev);
        ev.type = PL_MIDI_NOTE_OFF; ev.note = note; ev.velocity = 0;
        (void)pl_midi_delay_push(md, (long long)(i * 2 + 1), &ev);
    }

    /* Alles in einem grossen Block entnehmen. */
    n = pl_midi_delay_pop(md, 0, 100000, out, offs, 64);
    for (i = 0; i < n; i++)
        balance_apply(&bal, &out[i]);

    {
        const int ok = (n > 0)
                    && (bal.totalOn > 0)
                    && (bal.totalOn == bal.totalOff)
                    && balance_all_closed(&bal)
                    && (bal.everNegative == 0);
        snprintf(detail, sizeof(detail),
                 "geliefert=%d, Note-Ons=%d, Note-Offs=%d, offene=%s, Duplikate=%s",
                 n, bal.totalOn, bal.totalOff,
                 balance_all_closed(&bal) ? "0" : ">0",
                 bal.everNegative ? "ja" : "nein");
        check(ok, "N2 Delay-Ueberlast", detail);
    }

    pl_midi_delay_destroy(&md);
}

/* --------------------------------------------------------------------- */
/* N3: Latenzaenderung waehrend gehaltener Note                         */
/* --------------------------------------------------------------------- */
static void test_n3(void)
{
    PL_MidiDelay* md = pl_midi_delay_create(64);
    PL_MidiEvent ev;
    PL_MidiEvent out[64];
    int offs[64];
    NoteBalance bal;
    int n;
    char detail[200];

    if (md == NULL) { check(0, "N3 Latenzaenderung", "create fehlgeschlagen"); return; }

    pl_midi_delay_clear(md);
    balance_reset(&bal);

    /* Note-On/Off gepuffert mit Delay 3200 (Latenz wie FFT 4096). */
    pl_midi_delay_set_delay(md, 3200);
    memset(&ev, 0, sizeof ev);
    ev.channel = 1; ev.type = PL_MIDI_NOTE_ON; ev.note = 69; ev.velocity = 100;
    (void)pl_midi_delay_push(md, 100, &ev);
    ev.type = PL_MIDI_NOTE_OFF; ev.note = 69; ev.velocity = 0;
    (void)pl_midi_delay_push(md, 200, &ev);

    /* Latenz aendern (FFT/Oversampling-Wechsel) -> beide sofort faellig. */
    pl_midi_delay_set_delay(md, 0);
    n = pl_midi_delay_pop(md, 0, 1000, out, offs, 64);
    { int i; for (i = 0; i < n; i++) balance_apply(&bal, &out[i]); }

    /* Zurueck auf hohe Latenz, neue Note; erneut wechseln. */
    pl_midi_delay_set_delay(md, 5000);
    ev.type = PL_MIDI_NOTE_ON; ev.note = 72; ev.velocity = 100;
    (void)pl_midi_delay_push(md, 300, &ev);
    ev.type = PL_MIDI_NOTE_OFF; ev.note = 72; ev.velocity = 0;
    (void)pl_midi_delay_push(md, 400, &ev);
    pl_midi_delay_set_delay(md, 100);
    {
        int m = pl_midi_delay_pop(md, 0, 100000, out, offs, 64), i;
        for (i = 0; i < m; i++) balance_apply(&bal, &out[i]);
    }

    {
        const int ok = (bal.totalOn == 2) && (bal.totalOff == 2)
                    && balance_all_closed(&bal) && (bal.everNegative == 0);
        snprintf(detail, sizeof(detail),
                 "Note-Ons=%d, Note-Offs=%d, offene=%s, Duplikate=%s",
                 bal.totalOn, bal.totalOff,
                 balance_all_closed(&bal) ? "0" : ">0",
                 bal.everNegative ? "ja" : "nein");
        check(ok, "N3 Latenzaenderung", detail);
    }

    pl_midi_delay_destroy(&md);
}

/* --------------------------------------------------------------------- */
/* N4: Panik                                                           */
/* --------------------------------------------------------------------- */
static void test_n4(void)
{
    PL_MidiOut* mo = pl_midi_out_create();
    PL_PitchResult r;
    PL_MidiEvent evs[8];
    PL_MidiEvent pev[8];
    int f, k, n;
    int sawAllNotesOff = 0, sawBend = 0, bendVal = -1;
    char detail[200];

    if (mo == NULL) { check(0, "N4 Panik", "create fehlgeschlagen"); return; }

    pl_midi_out_reset(mo);
    pl_midi_out_setBendRange(mo, 2);
    pl_midi_out_setVelocityFloorDb(mo, -90.0f);
    make_note(&r, 69, 0.95f, 0.2f);

    /* Note etablieren. */
    for (f = 0; f < 10; f++)
        (void)pl_midi_out_process(mo, &r, HOP_DT, evs, 8);

    /* Panik anfordern (wie releaseResources / Transport-Stop / Moduswechsel). */
    pl_midi_out_request_panic(mo);
    {
        const int req1 = pl_midi_out_take_panic(mo);
        const int req2 = pl_midi_out_take_panic(mo);   /* Flag ist konsumiert */
        n = pl_midi_out_panic(mo, pev, 8);
        for (k = 0; k < n; k++) {
            if (pev[k].type == PL_MIDI_ALL_NOTES_OFF)
                sawAllNotesOff = 1;
            if (pev[k].type == PL_MIDI_PITCH_BEND) {
                sawBend = 1;
                bendVal = pev[k].bend14;
            }
        }
        {
            const int ok = (req1 == 1) && (req2 == 0)
                        && sawAllNotesOff && sawBend && (bendVal == 8192)
                        && (pl_midi_out_getActiveNote(mo) < 0);
            snprintf(detail, sizeof(detail),
                     "Request=%d/%d, AllNotesOff=%d, Bend=%d, activeNote=%d",
                     req1, req2, sawAllNotesOff, bendVal,
                     pl_midi_out_getActiveNote(mo));
            check(ok, "N4 Panik", detail);
        }
    }

    pl_midi_out_destroy(&mo);
}

/* --------------------------------------------------------------------- */
/* N5: Velocity-Kurve                                                   */
/* --------------------------------------------------------------------- */
static void test_n5(void)
{
    PL_MidiOut* mo = pl_midi_out_create();
    char detail[220];
    int v60, v48, v24, v6, v0;
    int mono = 1;
    double db;

    if (mo == NULL) { check(0, "N5 Velocity-Kurve", "create fehlgeschlagen"); return; }

    pl_midi_out_setVelocityFloorDb(mo, -48.0f);
    pl_midi_out_setVelocityCeilingDb(mo, -6.0f);

    v60 = pl_midi_out_velocity_from_rms(mo, (float)db_to_rms(-60.0));
    v48 = pl_midi_out_velocity_from_rms(mo, (float)db_to_rms(-48.0));
    v24 = pl_midi_out_velocity_from_rms(mo, (float)db_to_rms(-24.0));
    v6  = pl_midi_out_velocity_from_rms(mo, (float)db_to_rms(-6.0));
    v0  = pl_midi_out_velocity_from_rms(mo, (float)db_to_rms(0.0));

    /* Monotonie ueber den gesamten Bereich. */
    {
        int prev = -1;
        for (db = -84.0; db <= 3.0; db += 0.5) {
            int v = pl_midi_out_velocity_from_rms(mo, (float)db_to_rms(db));
            if (v < prev) { mono = 0; break; }
            prev = v;
        }
    }

    {
        /* Erwartung: -60 -> 0 (kein Note-On), -48 -> 1, -24 -> 73,
           -6 -> 127, 0 -> 127. */
        const int ok = (v60 == 0) && (v48 == 1) && (v24 == 73)
                    && (v6 == 127) && (v0 == 127) && mono;
        snprintf(detail, sizeof(detail),
                 "-60->%d, -48->%d, -24->%d, -6->%d, 0->%d, monoton=%d",
                 v60, v48, v24, v6, v0, mono);
        check(ok, "N5 Velocity-Kurve", detail);
    }

    /* Unter dem Floor darf kein Note-On entstehen; bei -24 Velocity 73. */
    {
        PL_MidiOut* m2 = pl_midi_out_create();
        PL_PitchResult r;
        PL_MidiEvent evs[8];
        int f, k, n, onCount = 0, onVel = -1;
        pl_midi_out_setVelocityFloorDb(m2, -48.0f);
        pl_midi_out_setVelocityCeilingDb(m2, -6.0f);
        pl_midi_out_reset(m2);

        make_note(&r, 69, 0.95f, (float)db_to_rms(-60.0));
        for (f = 0; f < 20; f++) {
            n = pl_midi_out_process(m2, &r, HOP_DT, evs, 8);
            for (k = 0; k < n; k++)
                if (pl_midi_event_effective_type(&evs[k]) == PL_MIDI_NOTE_ON)
                    onCount++;
        }
        {
            const int noOnBelow = (onCount == 0);
            /* Jetzt -24 dBFS -> genau ein Note-On, Velocity 73. */
            make_note(&r, 69, 0.95f, (float)db_to_rms(-24.0));
            for (f = 0; f < 20; f++) {
                n = pl_midi_out_process(m2, &r, HOP_DT, evs, 8);
                for (k = 0; k < n; k++)
                    if (pl_midi_event_effective_type(&evs[k]) == PL_MIDI_NOTE_ON) {
                        onCount++;
                        onVel = evs[k].velocity;
                    }
            }
            snprintf(detail, sizeof(detail),
                     "unter Floor Note-Ons=%d (Soll 0), bei -24 dBFS Note-Ons=%d Velocity=%d (Soll 1/73)",
                     onCount - 1, onCount - 0, onVel);
            check(noOnBelow && onCount == 1 && onVel == 73,
                  "N5 Gate/Note-On aus Pegel", detail);
        }
        pl_midi_out_destroy(&m2);
    }

    pl_midi_out_destroy(&mo);
}

/* --------------------------------------------------------------------- */
/* N6: Velocity-Stabilitaet                                            */
/* --------------------------------------------------------------------- */
static void test_n6(void)
{
    PL_MidiOut* mo = pl_midi_out_create();
    PL_PitchResult r;
    PL_MidiEvent evs[8];
    const long frames = (long)(5.0 / (double)HOP_DT);
    long f;
    int k, n;
    int onCount = 0, firstVel = -1, velChanged = 0;
    char detail[200];

    if (mo == NULL) { check(0, "N6 Velocity-Stabilitaet", "create fehlgeschlagen"); return; }

    pl_midi_out_reset(mo);
    pl_midi_out_setVelocityFloorDb(mo, -48.0f);
    pl_midi_out_setVelocityCeilingDb(mo, -6.0f);
    make_note(&r, 69, 0.95f, (float)db_to_rms(-24.0));

    for (f = 0; f < frames; f++) {
        n = pl_midi_out_process(mo, &r, HOP_DT, evs, 8);
        for (k = 0; k < n; k++) {
            if (pl_midi_event_effective_type(&evs[k]) == PL_MIDI_NOTE_ON) {
                onCount++;
                if (firstVel < 0)
                    firstVel = evs[k].velocity;
                else if (evs[k].velocity != firstVel)
                    velChanged = 1;
            }
        }
    }

    {
        const int ok = (onCount == 1) && (velChanged == 0) && (firstVel == 73);
        snprintf(detail, sizeof(detail),
                 "Note-Ons ueber 5 s=%d (Soll 1), Velocity=%d (Soll 73), geflackert=%d",
                 onCount, firstVel, velChanged);
        check(ok, "N6 Velocity-Stabilitaet", detail);
    }

    pl_midi_out_destroy(&mo);
}

/* --------------------------------------------------------------------- */
/* N7: Note-On mit Velocity 0 == Note-Off                              */
/* --------------------------------------------------------------------- */
static void test_n7(void)
{
    PL_MidiEvent ev;
    int t0, t1, t2;
    char detail[160];

    memset(&ev, 0, sizeof ev);
    ev.type = PL_MIDI_NOTE_ON; ev.note = 60; ev.velocity = 0;
    t0 = pl_midi_event_effective_type(&ev);
    ev.velocity = 100;
    t1 = pl_midi_event_effective_type(&ev);
    ev.type = PL_MIDI_NOTE_OFF;
    t2 = pl_midi_event_effective_type(&ev);

    snprintf(detail, sizeof(detail),
             "Note-On vel0 -> %d (Soll Note-Off=%d), Note-On vel100 -> %d, Note-Off -> %d",
             t0, PL_MIDI_NOTE_OFF, t1, t2);
    check(t0 == PL_MIDI_NOTE_OFF && t1 == PL_MIDI_NOTE_ON
          && t2 == PL_MIDI_NOTE_OFF, "N7 Velocity 0 = Note-Off", detail);
}

int main(void)
{
    printf("PitchLab MIDI-Out-Tests N1-N7 (SR=%d)\n", SR);
    test_n1();
    test_n2();
    test_n3();
    test_n4();
    test_n5();
    test_n6();
    test_n7();
    printf("SUMMARY: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
