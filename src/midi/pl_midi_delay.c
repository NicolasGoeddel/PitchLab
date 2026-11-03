/*
 * PitchLab - MIDI-Latenzausgleich (Meilenstein P4), Implementierung.
 *
 * Alle Ringmutationen (push/pop/Remap) laufen im Audio-Thread. set_delay()
 * schreibt nur atomare Zielwerte; die Neuberechnung der Zielzeitpunkte
 * erfolgt beim naechsten pop(). Damit: kein Locking, keine Allokation im
 * Audio-Pfad, keine verlorenen/duplizierten Events bei Latenzaenderung.
 */

#include "pl_midi_delay.h"

#include <stdlib.h>
#include <string.h>

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_ATOMIC_INT _Atomic int
# define PL_ATOMIC_LOAD(p)      atomic_load(p)
# define PL_ATOMIC_STORE(p, v)  atomic_store((p), (v))
#else
# define PL_ATOMIC_INT int
# define PL_ATOMIC_LOAD(p)      (*(p))
# define PL_ATOMIC_STORE(p, v)  (*(p) = (v))
#endif

typedef struct {
    long long   emitSample;
    long long   deliverSample;
    PL_MidiEvent ev;
} PL_DelayEntry;

struct PL_MidiDelay {
    int cap;
    int head;
    int count;
    int delayCurrent;
    PL_ATOMIC_INT pendingDelay;
    PL_ATOMIC_INT delaySet;
    PL_DelayEntry* entries;
};

PL_MidiDelay* pl_midi_delay_create(int capacity)
{
    PL_MidiDelay* md;

    if (capacity < 8)
        capacity = 8;

    md = (PL_MidiDelay*)calloc(1, sizeof(PL_MidiDelay));
    if (md == NULL)
        return NULL;

    md->entries = (PL_DelayEntry*)calloc((size_t)capacity, sizeof(PL_DelayEntry));
    if (md->entries == NULL) {
        free(md);
        return NULL;
    }

    md->cap = capacity;
    md->head = 0;
    md->count = 0;
    md->delayCurrent = 0;
    PL_ATOMIC_STORE(&md->pendingDelay, 0);
    PL_ATOMIC_STORE(&md->delaySet, 0);
    return md;
}

void pl_midi_delay_destroy(PL_MidiDelay** md)
{
    if (md == NULL || *md == NULL)
        return;
    free((*md)->entries);
    free(*md);
    *md = NULL;
}

void pl_midi_delay_reset(PL_MidiDelay* md)
{
    if (md == NULL)
        return;
    md->head = 0;
    md->count = 0;
}

void pl_midi_delay_set_delay(PL_MidiDelay* md, int delaySamples)
{
    if (md == NULL)
        return;
    if (delaySamples < 0)
        delaySamples = 0;
    PL_ATOMIC_STORE(&md->pendingDelay, delaySamples);
    PL_ATOMIC_STORE(&md->delaySet, 1);
}

int pl_midi_delay_get_delay(const PL_MidiDelay* md)
{
    return (md == NULL) ? 0 : md->delayCurrent;
}

/* Latenzaenderung anwenden: alle ausstehenden Zielzeitpunkte neu berechnen.
   Da emitSample monoton in Einfuegereihenfolge ist und ein konstanter Delay
   addiert wird, bleibt die Reihenfolge erhalten (keine Duplikate/Verluste). */
static void pl_midi_delay_apply_pending(PL_MidiDelay* md)
{
    int k;
    int delay;

    if (md == NULL)
        return;
    if (!PL_ATOMIC_LOAD(&md->delaySet))
        return;

    delay = PL_ATOMIC_LOAD(&md->pendingDelay);
    if (delay < 0)
        delay = 0;

    for (k = 0; k < md->count; k++) {
        int idx = (md->head + k) % md->cap;
        md->entries[idx].deliverSample = md->entries[idx].emitSample + (long long)delay;
    }
    md->delayCurrent = delay;
    PL_ATOMIC_STORE(&md->delaySet, 0);
}

int pl_midi_delay_push(PL_MidiDelay* md,
                       long long emitSample,
                       const PL_MidiEvent* ev)
{
    int idx;

    if (md == NULL || ev == NULL)
        return 0;

    /* Latenzaenderung vor dem Einfuegen anwenden, damit der neue Event mit
       dem aktuellen Delay geplant wird. */
    pl_midi_delay_apply_pending(md);

    if (md->count >= md->cap)
        return 0;   /* voll: Event verwerfen statt zu allokieren */

    idx = (md->head + md->count) % md->cap;
    md->entries[idx].emitSample = emitSample;
    md->entries[idx].deliverSample = emitSample + (long long)md->delayCurrent;
    md->entries[idx].ev = *ev;
    md->count++;
    return 1;
}

int pl_midi_delay_pop(PL_MidiDelay* md,
                      long long blockStart,
                      int blockLen,
                      PL_MidiEvent* outEvents,
                      int* outOffsets,
                      int maxOut)
{
    int n = 0;
    long long blockEnd;

    if (md == NULL || outEvents == NULL || outOffsets == NULL || maxOut <= 0)
        return 0;
    if (blockLen < 0)
        blockLen = 0;

    pl_midi_delay_apply_pending(md);

    blockEnd = blockStart + (long long)blockLen;

    while (md->count > 0 && n < maxOut) {
        PL_DelayEntry* e = &md->entries[md->head];
        long long offset;

        if (e->deliverSample >= blockEnd)
            break;   /* fruehester ausstehender Event liegt hinter dem Block */

        offset = e->deliverSample - blockStart;
        if (offset < 0)
            offset = 0;   /* ueberfaellig -> sofort */

        outEvents[n] = e->ev;
        outOffsets[n] = (int)offset;
        n++;

        md->head = (md->head + 1) % md->cap;
        md->count--;
    }

    return n;
}
