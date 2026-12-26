/*
 * PitchLab - MIDI-Latenzausgleich (Meilenstein P4), Implementierung.
 *
 * Alle Ringmutationen (push/pop/Remap) laufen im Audio-Thread. set_delay()
 * schreibt nur atomare Zielwerte; die Neuberechnung der Zielzeitpunkte
 * erfolgt beim naechsten pop(). Damit: kein Locking, keine Allokation im
 * Audio-Pfad, keine verlorenen/duplizierten Events bei Latenzaenderung.
 *
 * Note-Off-Garantie im Ring:
 *  - Bei Ueberlauf wird das aelteste NOTE_ON verworfen (die Note wird nie
 *    gestartet -> kein haengender Ton) und, wenn direkt danach sein NOTE_OFF
 *    liegt, dieses gleich mit entfernt. Note-Offs eines bereits gestarteten
 *    Tons werden nie verworfen.
 *  - reset() verwirft Note-Ons/Bends, bewahrt aber gepufferte Note-Offs und
 *    stellt sie als sofort faellig zu.
 */

#include "pl_midi_delay.h"

#include <stdlib.h>
#include <string.h>

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_ATOMIC_INT _Atomic int
# define PL_ATOMIC_LOAD(p)      atomic_load(p)
# define PL_ATOMIC_STORE(p, v)  atomic_store((p), (v))
# define PL_ATOMIC_LOAD_RLX(p)     atomic_load_explicit((p), memory_order_relaxed)
# define PL_ATOMIC_STORE_RLX(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
# define PL_ATOMIC_STORE_REL(p, v) atomic_store_explicit((p), (v), memory_order_release)
# define PL_ATOMIC_EXCHANGE_ACQ_REL(p, v) \
    atomic_exchange_explicit((p), (v), memory_order_acq_rel)
# define PL_ATOMIC_FETCH_ADD_RLX(p, v) \
    atomic_fetch_add_explicit((p), (v), memory_order_relaxed)
#else
# define PL_ATOMIC_INT int
# define PL_ATOMIC_LOAD(p)      (*(p))
# define PL_ATOMIC_STORE(p, v)  (*(p) = (v))
# define PL_ATOMIC_LOAD_RLX(p)     (*(p))
# define PL_ATOMIC_STORE_RLX(p, v) (*(p) = (v))
# define PL_ATOMIC_STORE_REL(p, v) (*(p) = (v))
static int pl_atomic_exchange_acq_rel_fallback(PL_ATOMIC_INT* p, int v)
{
    int old = *p;
    *p = v;
    return old;
}
# define PL_ATOMIC_EXCHANGE_ACQ_REL(p, v) \
    pl_atomic_exchange_acq_rel_fallback((p), (v))
# define PL_ATOMIC_FETCH_ADD_RLX(p, v) (*(p) += (v))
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
    PL_ATOMIC_INT delayCurrent;
    PL_ATOMIC_INT pendingDelay;   /* Sentinel -1 = kein ausstehender Wunsch */
    /* WP-34: Anzahl verdraengter/verworfener Events (monoton, audio-thread-
     * sicher gezaehlt, aus jedem Thread lesbar). */
    PL_ATOMIC_INT droppedEvents;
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
    PL_ATOMIC_STORE_RLX(&md->delayCurrent, 0);
    PL_ATOMIC_STORE(&md->pendingDelay, -1);
    PL_ATOMIC_STORE_RLX(&md->droppedEvents, 0);
    return md;
}

unsigned long long pl_midi_delay_dropped_events(const PL_MidiDelay* md)
{
    if (md == NULL)
        return 0ull;
    return (unsigned long long)PL_ATOMIC_LOAD_RLX(
        (PL_ATOMIC_INT*)&md->droppedEvents);
}

void pl_midi_delay_destroy(PL_MidiDelay** md)
{
    if (md == NULL || *md == NULL)
        return;
    free((*md)->entries);
    free(*md);
    *md = NULL;
}

void pl_midi_delay_clear(PL_MidiDelay* md)
{
    if (md == NULL)
        return;
    md->head = 0;
    md->count = 0;
}

void pl_midi_delay_reset(PL_MidiDelay* md)
{
    int k, w;

    if (md == NULL)
        return;

    /* Gepufferte Note-Offs NICHT verwerfen: nur Note-Ons/Bends fallen weg,
       Note-Offs bleiben (sofort faellig). Kompaktierung in-place, keine
       Allokation -> audio-thread-sicher. */
    w = 0;
    for (k = 0; k < md->count; k++) {
        int src = (md->head + k) % md->cap;
        if (md->entries[src].ev.type == PL_MIDI_NOTE_OFF) {
            int dst = (md->head + w) % md->cap;
            if (dst != src)
                md->entries[dst] = md->entries[src];
            md->entries[dst].deliverSample = -1;   /* sofort */
            w++;
        }
    }
    md->count = w;
}

void pl_midi_delay_set_delay(PL_MidiDelay* md, int delaySamples)
{
    if (md == NULL)
        return;
    if (delaySamples < 0)
        delaySamples = 0;
    /* Audit D2: einzelnes Atomic mit Sentinel -1 (kein separater Flag, der
     * eine parallele Aenderung verlieren koennte). */
    PL_ATOMIC_STORE_REL(&md->pendingDelay, delaySamples);
}

int pl_midi_delay_get_delay(const PL_MidiDelay* md)
{
    return (md == NULL) ? 0 : PL_ATOMIC_LOAD_RLX(&md->delayCurrent);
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
    delay = PL_ATOMIC_EXCHANGE_ACQ_REL(&md->pendingDelay, -1);
    if (delay < 0)
        return;

    for (k = 0; k < md->count; k++) {
        int idx = (md->head + k) % md->cap;
        if (md->entries[idx].deliverSample < 0)
            continue; /* preserve reset()-flushed immediate NOTE_OFF */
        md->entries[idx].deliverSample =
            md->entries[idx].emitSample + (long long)delay;
    }
    PL_ATOMIC_STORE_RLX(&md->delayCurrent, delay);
}

/* Entfernt den Eintrag an Position pos (0..count-1) durch Nachruecken. */
static void pl_delay_remove_at(PL_MidiDelay* md, int pos)
{
    int k;
    for (k = pos; k < md->count - 1; k++) {
        int src = (md->head + k + 1) % md->cap;
        int dst = (md->head + k) % md->cap;
        md->entries[dst] = md->entries[src];
    }
    md->count--;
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

    if (md->count >= md->cap) {
        /* Audit D2 / WP-87a: Ueberlauf. MPE-sichere Verdraengungsreihenfolge:
         *   1. aeltestes PITCH_BEND (unschaedlich, kein haengender Ton),
         *   2. aeltestes CHANNEL_PRESSURE oder CC74 (Timbre/Slide; RPN/MCM-
         *      CCs 101/100/6/38 und All-Notes-/Sound-Off nie freiwillig),
         *   3. aeltestes NOTE_ON samt direkt folgendem NOTE_OFF (nur wenn
         *      beides auf Kanal UND Note passt).
         * So bleibt ein eingehendes NOTE_OFF auch bei MPE-CC-Flut erhalten. */
        int k;
        int victim = -1;
        for (k = 0; k < md->count; k++) {
            int i = (md->head + k) % md->cap;
            if (md->entries[i].ev.type == PL_MIDI_PITCH_BEND) {
                victim = k;
                break;
            }
        }
        if (victim >= 0) {
            pl_delay_remove_at(md, victim);
            PL_ATOMIC_FETCH_ADD_RLX(&md->droppedEvents, 1);
        } else {
            for (k = 0; k < md->count; k++) {
                int i = (md->head + k) % md->cap;
                const int t = md->entries[i].ev.type;
                if (t == PL_MIDI_CHANNEL_PRESSURE ||
                    (t == PL_MIDI_CC && md->entries[i].ev.note == 74)) {
                    victim = k;
                    break;
                }
            }
            if (victim >= 0) {
                pl_delay_remove_at(md, victim);
                PL_ATOMIC_FETCH_ADD_RLX(&md->droppedEvents, 1);
            } else {
                for (k = 0; k < md->count; k++) {
                    int i = (md->head + k) % md->cap;
                    if (md->entries[i].ev.type == PL_MIDI_NOTE_ON) {
                        victim = k;
                        break;
                    }
                }
                if (victim < 0) {
                    /* Kein verwerfbares Event (pathologisch): das neue Event
                     * wird nicht aufgenommen -> als Verlust zaehlen. */
                    PL_ATOMIC_FETCH_ADD_RLX(&md->droppedEvents, 1);
                    return 0;
                }
                {
                    int victimIdx = (md->head + victim) % md->cap;
                    int victimNote = md->entries[victimIdx].ev.note;
                    int victimCh = md->entries[victimIdx].ev.channel;
                    int removed = 1;
                    pl_delay_remove_at(md, victim);
                    /* Passendes Note-Off (jetzt an derselben Position) nur
                     * fuer Gleiche Note UND gleichen MPE-Kanal mitnehmen. */
                    if (victim < md->count) {
                        int nextIdx = (md->head + victim) % md->cap;
                        if (md->entries[nextIdx].ev.type == PL_MIDI_NOTE_OFF &&
                            md->entries[nextIdx].ev.note == victimNote &&
                            md->entries[nextIdx].ev.channel == victimCh) {
                            pl_delay_remove_at(md, victim);
                            removed++;
                        }
                    }
                    /* WP-34: verworfene Events (Note-On + ggf. Note-Off)
                     * zaehlen. */
                    PL_ATOMIC_FETCH_ADD_RLX(&md->droppedEvents, removed);
                }
            }
        }
    }

    idx = (md->head + md->count) % md->cap;
    md->entries[idx].emitSample = emitSample;
    md->entries[idx].deliverSample = emitSample
                                   + (long long)PL_ATOMIC_LOAD_RLX(&md->delayCurrent);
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
