/*
 * PitchLab - MIDI-Out Zustandsmaschine (Meilenstein P4), Implementierung.
 *
 * Reine C-Logik, keine Allokation/kein Logging. Siehe pl_midi_out.h.
 *
 * Note-Off-Garantie: Es gibt genau eine aktive Note (activeNote >= 0). Jeder
 * Pfad, der ein Note-On emittiert, setzt activeNote nur dann, wenn das
 * Note-On tatsaechlich geschrieben wurde. Ein Wechsel (Legato) emittiert
 * zuerst das Note-Off der alten Note. Hangover und Panik beenden sie
 * spaetestens nach PL_HANGOVER_SEC bzw. sofort. Damit kann kein Note-On
 * "offen" bleiben.
 */

#include "pl_midi_out.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_ATOMIC_INT            _Atomic int
# define PL_ATOMIC_FLOAT          _Atomic float
# define PL_ATOMIC_STORE(p, v)    atomic_store((p), (v))
# define PL_ATOMIC_EXCHANGE(p, v) atomic_exchange((p), (v))
# define PL_ATOMIC_LOAD_RLX(p)    atomic_load_explicit((p), memory_order_relaxed)
# define PL_ATOMIC_STORE_RLX(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
#else
# define PL_ATOMIC_INT int
# define PL_ATOMIC_FLOAT float
# define PL_ATOMIC_STORE(p, v)   (*(p) = (v))
# define PL_ATOMIC_EXCHANGE(p, v) ((*(p)) ? ((*(p)) = 0, 1) : 0)
# define PL_ATOMIC_LOAD_RLX(p)    (*(p))
# define PL_ATOMIC_STORE_RLX(p, v) (*(p) = (v))
#endif

#define PL_BEND_CENTER        ( 8192 )
#define PL_BEND_MAX           ( 16383 )
#define PL_BEND_DEADBAND      ( 8 )     /* Suppression unter der Hoerschwelle */
#define PL_NOTE_CONFIRM_FRAMES ( 3 )    /* ~16 ms Bestaetigung                */
#define PL_NOTE_HYST_CENTS    ( 40.0 )  /* Hysterese zum Notenzentrum         */
#define PL_HANGOVER_SEC       ( 0.150 ) /* 150 ms -> Note-Off + Bend-Reset    */

/* Velocity-Kennlinie. Defaults laut Spezifikation. */
#define PL_VEL_FLOOR_DB_DEF   ( -48.0f )
#define PL_VEL_CEIL_DB_DEF    ( -6.0f )
#define PL_VEL_FLOOR_MIN      ( -90.0f )
#define PL_VEL_FLOOR_MAX      ( -12.0f )
#define PL_VEL_CEIL_MIN       ( -30.0f )
#define PL_VEL_CEIL_MAX       ( 0.0f )
/* 3 dB Hysterese (Schmitt-Trigger) vor dem Note-On-Entscheid: Oeffnen am
 * Floor, Schliessen 3 dB darunter -> kein Flackern/Notenausloesen durch
 * leises Rauschen am Floor. */
#define PL_VEL_HYST_DB        ( 3.0f )

struct PL_MidiOut {
    PL_ATOMIC_FLOAT a4;
    PL_ATOMIC_INT   bendRange;   /* 1..24 Halbtoene */
    int             channel;     /* 1..16 */
    PL_ATOMIC_FLOAT gate;

    PL_ATOMIC_FLOAT velocityFloorDb;
    PL_ATOMIC_FLOAT velocityCeilingDb;

    int   activeNote;  /* -1 = keine */
    int   lastBend14;
    int   candNote;
    int   candCount;
    float unvoicedTime;
    int   levelGateOpen;   /* Schmitt-Trigger-Zustand um den Floor */

    PL_ATOMIC_INT panicRequested;
};

PL_MidiOut* pl_midi_out_create(void)
{
    PL_MidiOut* mo = (PL_MidiOut*)calloc(1, sizeof(PL_MidiOut));
    if (mo == NULL)
        return NULL;

    PL_ATOMIC_STORE_RLX(&mo->a4, 440.0f);
    PL_ATOMIC_STORE_RLX(&mo->bendRange, 2);
    mo->channel = 1;
    PL_ATOMIC_STORE_RLX(&mo->gate, 0.7f);
    PL_ATOMIC_STORE_RLX(&mo->velocityFloorDb, PL_VEL_FLOOR_DB_DEF);
    PL_ATOMIC_STORE_RLX(&mo->velocityCeilingDb, PL_VEL_CEIL_DB_DEF);
    PL_ATOMIC_STORE(&mo->panicRequested, 0);
    pl_midi_out_reset(mo);
    return mo;
}

void pl_midi_out_destroy(PL_MidiOut** mo)
{
    if (mo == NULL || *mo == NULL)
        return;
    free(*mo);
    *mo = NULL;
}

void pl_midi_out_reset(PL_MidiOut* mo)
{
    if (mo == NULL)
        return;
    mo->activeNote = -1;
    mo->lastBend14 = PL_BEND_CENTER;
    mo->candNote = -1;
    mo->candCount = 0;
    mo->unvoicedTime = 0.0f;
    mo->levelGateOpen = 0;
}

void pl_midi_out_setA4(PL_MidiOut* mo, float a4Hz)
{
    if (mo == NULL)
        return;
    if (!isfinite(a4Hz) || a4Hz < 300.0f || a4Hz > 600.0f)
        a4Hz = 440.0f;
    PL_ATOMIC_STORE_RLX(&mo->a4, a4Hz);
}

void pl_midi_out_setBendRange(PL_MidiOut* mo, int semitones)
{
    if (mo == NULL)
        return;
    if (semitones < 1)  semitones = 1;
    if (semitones > 24) semitones = 24;
    PL_ATOMIC_STORE_RLX(&mo->bendRange, semitones);
}

void pl_midi_out_setChannel(PL_MidiOut* mo, int channel)
{
    if (mo == NULL)
        return;
    if (channel < 1)  channel = 1;
    if (channel > 16) channel = 16;
    mo->channel = channel;
}

void pl_midi_out_setGate(PL_MidiOut* mo, float gate)
{
    if (mo == NULL)
        return;
    if (!isfinite(gate))
        gate = 0.7f;
    PL_ATOMIC_STORE_RLX(&mo->gate, gate < 0.0f ? 0.0f : (gate > 1.0f ? 1.0f : gate));
}

void pl_midi_out_setVelocityFloorDb(PL_MidiOut* mo, float db)
{
    if (mo == NULL)
        return;
    if (!isfinite(db))
        db = PL_VEL_FLOOR_DB_DEF;
    if (db < PL_VEL_FLOOR_MIN) db = PL_VEL_FLOOR_MIN;
    if (db > PL_VEL_FLOOR_MAX) db = PL_VEL_FLOOR_MAX;
    PL_ATOMIC_STORE_RLX(&mo->velocityFloorDb, db);
}

void pl_midi_out_setVelocityCeilingDb(PL_MidiOut* mo, float db)
{
    if (mo == NULL)
        return;
    if (!isfinite(db))
        db = PL_VEL_CEIL_DB_DEF;
    if (db < PL_VEL_CEIL_MIN) db = PL_VEL_CEIL_MIN;
    if (db > PL_VEL_CEIL_MAX) db = PL_VEL_CEIL_MAX;
    PL_ATOMIC_STORE_RLX(&mo->velocityCeilingDb, db);
}

/* Effektive Grenzen: ceiling nie <= floor (intern sortiert). */
static void pl_vel_bounds(const PL_MidiOut* mo, float* floorDb, float* ceilDb)
{
    float f = PL_ATOMIC_LOAD_RLX(&mo->velocityFloorDb);
    float c = PL_ATOMIC_LOAD_RLX(&mo->velocityCeilingDb);
    if (c <= f)
        c = f + 0.1f;
    *floorDb = f;
    *ceilDb = c;
}

static float pl_rms_to_db(float rms)
{
    if (!(rms > 0.0f))
        return -200.0f;
    return 20.0f * (float)log10((double)rms);
}

int pl_midi_out_velocity_from_rms(const PL_MidiOut* mo, float rms)
{
    float floorDb, ceilDb, db, t;
    int v;

    if (mo == NULL)
        return 0;

    pl_vel_bounds(mo, &floorDb, &ceilDb);
    db = pl_rms_to_db(rms);

    if (db < floorDb)
        return 0;               /* unter dem Floor: kein Note-On */
    if (db >= ceilDb)
        return 127;             /* ueber dem Ceiling: maximal */

    /* dB-lineare Abbildung: Warum dB und nicht linear?
     * Das Hoerempfinden ist naeherungsweise logarithmisch (dB). Eine
     * dB-lineare Kennlinie bildet leise/laute Anschlaege gleichmaessig auf
     * die 1..127-Stufen ab; eine lineare Amplitudenkennlinie wuerde leise
     * Signale staucht (fast alle im unteren Bereich). */
    t = (db - floorDb) / (ceilDb - floorDb);   /* 0..1 */
    v = 1 + (int)floorf(t * 126.0f + 0.5f);
    if (v < 1)   v = 1;
    if (v > 127) v = 127;
    return v;
}

int pl_midi_event_effective_type(const PL_MidiEvent* ev)
{
    if (ev == NULL)
        return 0;
    /* MIDI-Konvention: Note-On mit Velocity 0 gilt als Note-Off. */
    if (ev->type == PL_MIDI_NOTE_ON && ev->velocity == 0)
        return PL_MIDI_NOTE_OFF;
    return ev->type;
}

int pl_midi_out_getActiveNote(const PL_MidiOut* mo)
{
    return (mo == NULL) ? -1 : mo->activeNote;
}

int pl_midi_out_getBend14(const PL_MidiOut* mo)
{
    return (mo == NULL) ? PL_BEND_CENTER : mo->lastBend14;
}

/* Schreibt ein Note-On. Gibt 1 bei Erfolg (geschrieben) zurueck. Velocity
 * wird auf 1..127 geklemmt; die Zustandsmaschine setzt activeNote nur bei
 * Erfolg (Invariante: kein Note-On ohne Buchfuehrung). */
static int pl_emit_note_on(PL_MidiOut* mo, int note, int vel,
                           PL_MidiEvent* out, int* n, int maxOut)
{
    if (*n >= maxOut)
        return 0;
    if (vel < 1)   vel = 1;
    if (vel > 127) vel = 127;
    out[*n].type = PL_MIDI_NOTE_ON;
    out[*n].channel = mo->channel;
    out[*n].note = note;
    out[*n].velocity = vel;
    out[*n].bend14 = 0;
    (*n)++;
    return 1;
}

static int pl_emit_note_off(PL_MidiOut* mo, int note,
                            PL_MidiEvent* out, int* n, int maxOut)
{
    if (*n >= maxOut)
        return 0;
    out[*n].type = PL_MIDI_NOTE_OFF;
    out[*n].channel = mo->channel;
    out[*n].note = note;
    out[*n].velocity = 0;
    out[*n].bend14 = 0;
    (*n)++;
    return 1;
}

static void pl_emit_bend(PL_MidiOut* mo, int bend14, PL_MidiEvent* out, int* n, int maxOut)
{
    if (*n < maxOut) {
        out[*n].type = PL_MIDI_PITCH_BEND;
        out[*n].channel = mo->channel;
        out[*n].note = 0;
        out[*n].velocity = 0;
        out[*n].bend14 = bend14;
        (*n)++;
    }
    mo->lastBend14 = bend14;
}

/* Velocity fuer das aktuelle Analyse-Ergebnis. r->rms ist das RMS des
 * Analysefensters (~50 ms) des (monophonen) Analysesignals. */
static int pl_velocity_for(const PL_MidiOut* mo, const PL_PitchResult* r)
{
    int v = pl_midi_out_velocity_from_rms(mo, r->rms);
    return (v < 1) ? 1 : v;
}

int pl_midi_out_process(PL_MidiOut* mo,
                        const PL_PitchResult* r,
                        float dtSec,
                        PL_MidiEvent* out,
                        int maxOut)
{
    int n = 0;
    int voiced;
    int noteOnAllowed;
    int note;
    float floorDb, ceilDb, levelDb;

    if (mo == NULL || r == NULL || out == NULL || maxOut <= 0)
        return 0;

    if (!(dtSec > 0.0f) || !isfinite(dtSec))
        dtSec = 0.00533f;

    pl_vel_bounds(mo, &floorDb, &ceilDb);
    levelDb = pl_rms_to_db(r->rms);

    /* Schwellwert-Hysterese (3 dB) um den Floor: verhindert, dass leises
     * Rauschen am Floor Noten ausloest bzw. flackert. */
    if (!mo->levelGateOpen) {
        if (levelDb >= floorDb)
            mo->levelGateOpen = 1;
    } else {
        if (levelDb < floorDb - PL_VEL_HYST_DB)
            mo->levelGateOpen = 0;
    }

    voiced = (r->voiced != 0) && (r->midiNote >= 0)
          && (r->confidence >= PL_ATOMIC_LOAD_RLX(&mo->gate));
    noteOnAllowed = voiced && mo->levelGateOpen;
    note = r->midiNote;

    if (voiced)
        mo->unvoicedTime = 0.0f;
    else
        mo->unvoicedTime += dtSec;

    if (mo->activeNote < 0) {
        /* Noch keine Note aktiv: Note-On erst nach 3 bestaetigenden Frames
           und nur, wenn der Pegel-Gate offen ist. */
        if (noteOnAllowed) {
            if (note == mo->candNote) {
                mo->candCount++;
            } else {
                mo->candNote = note;
                mo->candCount = 1;
            }
            if (mo->candCount >= PL_NOTE_CONFIRM_FRAMES) {
                if (pl_emit_note_on(mo, note, pl_velocity_for(mo, r),
                                    out, &n, maxOut)) {
                    mo->activeNote = note;
                    mo->candCount = 0;
                    mo->lastBend14 = PL_BEND_CENTER;
                }
            }
        }
    } else {
        if (voiced) {
            if (note != mo->activeNote) {
                if (note == mo->candNote) {
                    mo->candCount++;
                } else {
                    mo->candNote = note;
                    mo->candCount = 1;
                }

                /* Hysterese: Notenwechsel nur, wenn die neue Note 3 Frames
                   bestaetigt ist UND die Tonhoehe klar (>= 40 cents vom Rand
                   weg, also < 40 cents vom Zentrum) in der neuen Note liegt.
                   Audit D2: f0Fast/a4 nur bei gueltigen Werten (kein -inf/NaN),
                   und beim Legato-Wechsel wird ein zurueckgesetzter Bend auch
                   als PITCH_BEND(8192) an externe Synths gemeldet. */
                {
                    const float a4Val = PL_ATOMIC_LOAD_RLX(&mo->a4);
                    if (r->f0Fast > 0.0f && isfinite(r->f0Fast)
                        && a4Val > 0.0f && isfinite(a4Val)) {
                        const double midiF = 69.0
                            + 12.0 * (log((double)r->f0Fast / (double)a4Val)
                                      / log(2.0));
                        const double centsNew =
                            100.0 * (midiF - (double)note);
                        const int needCenterBend =
                            (mo->lastBend14 != PL_BEND_CENTER) ? 1 : 0;
                        const int needSlots = 2 + needCenterBend;

                        if (mo->candCount >= PL_NOTE_CONFIRM_FRAMES
                            && fabs(centsNew) < PL_NOTE_HYST_CENTS) {
                            /* Legato: ALTES Note-Off ZUERST, ggf. Bend-Reset,
                               dann neues Note-On. Genau ein Note-Off pro
                               Note-On (kein haengender Ton). */
                            if (n + needSlots <= maxOut) {
                                pl_emit_note_off(mo, mo->activeNote, out, &n,
                                                 maxOut);
                                if (needCenterBend)
                                    pl_emit_bend(mo, PL_BEND_CENTER, out, &n,
                                                 maxOut);
                                if (pl_emit_note_on(mo, note,
                                                    pl_velocity_for(mo, r),
                                                    out, &n, maxOut)) {
                                    mo->activeNote = note;
                                    mo->candCount = 0;
                                    mo->lastBend14 = PL_BEND_CENTER;
                                } else {
                                    /* Note-On nicht geschrieben: alte Note ist
                                       beendet. */
                                    mo->activeNote = -1;
                                }
                            }
                        }
                    }
                }
            } else {
                mo->candNote = note;
                mo->candCount = 0;
            }
        }

        /* Hangover: laenger als 150 ms unvoiced -> Note-Off + Bend-Reset. */
        if (mo->activeNote >= 0 && !voiced
            && mo->unvoicedTime >= (float)PL_HANGOVER_SEC) {
            pl_emit_note_off(mo, mo->activeNote, out, &n, maxOut);
            mo->activeNote = -1;
            mo->candCount = 0;
            mo->candNote = -1;
            if (mo->lastBend14 != PL_BEND_CENTER)
                pl_emit_bend(mo, PL_BEND_CENTER, out, &n, maxOut);
        }
    }

    /* Bend aus dem ungeglaetteten f0 (f0Fast), max. ein Event pro Hop. */
    if (mo->activeNote >= 0 && voiced && r->f0Fast > 0.0f) {
        double noteFreq = (double)PL_ATOMIC_LOAD_RLX(&mo->a4)
                        * pow(2.0, ((double)mo->activeNote - 69.0) / 12.0);
        double cents = 1200.0 * (log((double)r->f0Fast / noteFreq) / log(2.0));
        double b = (double)PL_BEND_CENTER
                 + cents / (100.0 * (double)PL_ATOMIC_LOAD_RLX(&mo->bendRange))
                   * (double)PL_BEND_CENTER;
        int bend14;

        if (!isfinite(b))
            b = (double)PL_BEND_CENTER;
        bend14 = (int)floor(b + 0.5);
        if (bend14 < 0)            bend14 = 0;
        if (bend14 > PL_BEND_MAX)  bend14 = PL_BEND_MAX;

        if (abs(bend14 - mo->lastBend14) >= PL_BEND_DEADBAND)
            pl_emit_bend(mo, bend14, out, &n, maxOut);
    }

    return n;
}

int pl_midi_out_panic(PL_MidiOut* mo, PL_MidiEvent* out, int maxOut)
{
    int n = 0;

    if (mo != NULL) {
        /* Zustand immer loeschen, auch ohne Ausgabepuffer. */
        mo->activeNote = -1;
        mo->candNote = -1;
        mo->candCount = 0;
        mo->unvoicedTime = 0.0f;
        mo->levelGateOpen = 0;
    }

    if (mo == NULL || out == NULL || maxOut <= 0)
        return 0;

    /* All-Notes-Off (beendet alle klingenden Noten). */
    if (n < maxOut) {
        out[n].type = PL_MIDI_ALL_NOTES_OFF;
        out[n].channel = mo->channel;
        out[n].note = 0;
        out[n].velocity = 0;
        out[n].bend14 = 0;
        n++;
    }
    /* All-Sound-Off (belt & braces: beendet auch gehaltene/ausklingende Töne). */
    if (n < maxOut) {
        out[n].type = PL_MIDI_ALL_SOUND_OFF;
        out[n].channel = mo->channel;
        out[n].note = 0;
        out[n].velocity = 0;
        out[n].bend14 = 0;
        n++;
    }
    /* Pitch-Bend-Reset auf Mitte. */
    if (n < maxOut) {
        out[n].type = PL_MIDI_PITCH_BEND;
        out[n].channel = mo->channel;
        out[n].note = 0;
        out[n].velocity = 0;
        out[n].bend14 = PL_BEND_CENTER;
        n++;
    }
    mo->lastBend14 = PL_BEND_CENTER;
    return n;
}

void pl_midi_out_request_panic(PL_MidiOut* mo)
{
    if (mo == NULL)
        return;
    PL_ATOMIC_STORE(&mo->panicRequested, 1);
}

int pl_midi_out_take_panic(PL_MidiOut* mo)
{
    if (mo == NULL)
        return 0;
    return PL_ATOMIC_EXCHANGE(&mo->panicRequested, 0);
}
