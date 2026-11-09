/*
 * PitchLab - komponierbare Faktor-Kette (WP-41), Implementierung.
 *
 * Reine C11-Logik. create() allokiert die Kette; eval()/set_slot()/clear()
 * sind allokations- und lockfrei. Die Quellen werden mit ihrem Slot-Wert als
 * `paramSemitones` aufgerufen; die Kette summiert die Halbton-Ergebnisse und
 * rechnet am Ende EINMAL in einen geklemmten Faktor um.
 *
 * Ausnahme (Bit-Identitaet, siehe Header): genau ein aktiver OFFSET-Slot =>
 * der Faktor der Quelle wird unveraendert durchgereicht.
 */

#include "pl_factor_chain.h"
#include "pl_factor_resolver.h"   /* PL_FACTOR_MIN, PL_FACTOR_MAX */

#include <stdlib.h>
#include <string.h>
#include <math.h>

struct PL_FactorChain {
    PL_FactorSlot slots[PL_FACTOR_CHAIN_MAX_SLOTS];
    int           nslots;
};

/* ------------------------------------------------------------------ */
/* Hilfsfunktionen                                                    */
/* ------------------------------------------------------------------ */

static void chain_zero_result(PL_FactorResult* r)
{
    r->semitones = 0.0f;
    r->factor    = 1.0f;
    r->valid     = 0;
    r->clamped   = 0;
}

static void chain_clear_slots(PL_FactorChain* c)
{
    int i;
    for (i = 0; i < PL_FACTOR_CHAIN_MAX_SLOTS; i++) {
        c->slots[i].source    = NULL;
        c->slots[i].kind      = PL_SLOT_OFFSET;
        c->slots[i].semitones = 0.0f;
    }
    c->nslots = 0;
}

/* Anzahl aktiver ABSOLUTE-Slots, optional mit Ausschluss eines Index. */
static int chain_count_absolutes(const PL_FactorSlot* slots, int n, int skip)
{
    int i, nabs = 0;
    for (i = 0; i < n; i++) {
        if (i == skip)
            continue;
        if (slots[i].source != NULL && slots[i].kind == PL_SLOT_ABSOLUTE)
            nabs++;
    }
    return nabs;
}

/* ------------------------------------------------------------------ */
/* Freie Kombinationsfunktion                                         */
/* ------------------------------------------------------------------ */

int pl_factor_combine_eval(PL_FactorSlot* slots, int nSlots,
                           const PL_AnalysisFrame* frame,
                           PL_FactorResult* out)
{
    PL_FactorResult r;
    int i, nActive = 0, singleIdx = -1;
    int absPresent = 0, absValid = 0, anyOffsetValid = 0;
    int hasAbsSlot = 0;
    float sum = 0.0f;
    double raw;

    if (out == NULL || slots == NULL || nSlots < 0)
        return PL_FACTOR_CHAIN_ERR_RANGE;

    chain_zero_result(&r);

    /* Hoechstens ein aktiver ABSOLUTE-Slot - sonst Ablehnung. */
    if (chain_count_absolutes(slots, nSlots, -1) > 1) {
        *out = r;
        return PL_FACTOR_CHAIN_ERR_MULTI_ABSOLUTE;
    }

    for (i = 0; i < nSlots; i++) {
        if (slots[i].source == NULL)
            continue;
        nActive++;
        singleIdx = (nActive == 1) ? i : -2;
    }

    if (nActive == 0) {
        *out = r;   /* valid == 0, factor == 1 */
        return PL_FACTOR_CHAIN_OK;
    }

    /* Bit-Identitaet: genau ein OFFSET-Slot => Faktor unveraendert durchreichen. */
    if (nActive == 1 && slots[singleIdx].kind == PL_SLOT_OFFSET) {
        PL_FactorValue v;
        int ok = pl_factor_source_process_block(slots[singleIdx].source,
                                                frame,
                                                slots[singleIdx].semitones,
                                                &v);
        if (ok && v.valid) {
            r.valid     = 1;
            r.factor    = v.factor;
            r.semitones = v.semitones;
            r.clamped   = 0;   /* Quelle hat selbst bereits geklemmt */
        }
        *out = r;
        return PL_FACTOR_CHAIN_OK;
    }

    /* Mehrere Slots (oder ein ABSOLUTE-Slot): in Halbtoenen summieren. */
    for (i = 0; i < nSlots; i++) {
        PL_FactorValue v;
        int ok;

        if (slots[i].source == NULL)
            continue;

        ok = pl_factor_source_process_block(slots[i].source, frame,
                                            slots[i].semitones, &v);

        if (slots[i].kind == PL_SLOT_ABSOLUTE) {
            hasAbsSlot = 1;
            if (ok && v.valid) {
                absValid = 1;
                /* Referenz-/Grundnote wird von den Offsets abgezogen. */
                sum -= v.semitones;
            }
        } else if (ok && v.valid) {
            anyOffsetValid = 1;
            sum += v.semitones;
        }
    }

    absPresent = hasAbsSlot;

    /* valid: mit ABSOLUTE-Slot entscheidet dessen Quelle; ohne ihn genuegt
     * ein gueltiger OFFSET-Beitrag. */
    r.valid = absPresent ? absValid : anyOffsetValid;

    if (!r.valid) {
        *out = r;
        return PL_FACTOR_CHAIN_OK;
    }

    raw = pow(2.0, (double)sum / 12.0);
    if (!isfinite(raw)) {
        r.factor    = 1.0f;
        r.semitones = 0.0f;
        r.clamped   = 0;
        *out = r;
        return PL_FACTOR_CHAIN_OK;
    }

    if (raw < (double)PL_FACTOR_MIN) {
        r.factor  = PL_FACTOR_MIN;
        r.clamped = 1;
    } else if (raw > (double)PL_FACTOR_MAX) {
        r.factor  = PL_FACTOR_MAX;
        r.clamped = 1;
    } else {
        r.factor  = (float)raw;
        r.clamped = 0;
    }

    if (r.clamped) {
        /* Anzeigeform konsistent zum geklemmten Faktor. */
        r.semitones = (float)(12.0 * (log((double)r.factor) / log(2.0)));
    } else {
        r.semitones = sum;
    }

    *out = r;
    return PL_FACTOR_CHAIN_OK;
}

/* ------------------------------------------------------------------ */
/* Ketten-Handle                                                      */
/* ------------------------------------------------------------------ */

PL_FactorChain* pl_factor_chain_create(void)
{
    PL_FactorChain* c = (PL_FactorChain*)calloc(1, sizeof(PL_FactorChain));
    if (c == NULL)
        return NULL;
    chain_clear_slots(c);
    return c;
}

void pl_factor_chain_destroy(PL_FactorChain** chain)
{
    if (chain == NULL || *chain == NULL)
        return;
    free(*chain);
    *chain = NULL;
}

void pl_factor_chain_clear(PL_FactorChain* chain)
{
    if (chain == NULL)
        return;
    chain_clear_slots(chain);
}

int pl_factor_chain_set_slot(PL_FactorChain* chain, int index,
                             const PL_FactorSlot* slot)
{
    if (chain == NULL || slot == NULL)
        return PL_FACTOR_CHAIN_ERR_RANGE;
    if (index < 0 || index >= PL_FACTOR_CHAIN_MAX_SLOTS)
        return PL_FACTOR_CHAIN_ERR_RANGE;
    if (slot->kind != PL_SLOT_OFFSET && slot->kind != PL_SLOT_ABSOLUTE)
        return PL_FACTOR_CHAIN_ERR_RANGE;

    /* Ein zweiter AKTIVER ABSOLUTE-Slot wird abgelehnt, ohne zu schreiben. */
    if (slot->source != NULL && slot->kind == PL_SLOT_ABSOLUTE) {
        if (chain_count_absolutes(chain->slots, chain->nslots, index) > 0)
            return PL_FACTOR_CHAIN_ERR_MULTI_ABSOLUTE;
    }

    chain->slots[index] = *slot;
    if (index + 1 > chain->nslots)
        chain->nslots = index + 1;
    return PL_FACTOR_CHAIN_OK;
}

int pl_factor_chain_active_count(const PL_FactorChain* chain)
{
    int i, n = 0;
    if (chain == NULL)
        return 0;
    for (i = 0; i < chain->nslots; i++)
        if (chain->slots[i].source != NULL)
            n++;
    return n;
}

PL_FactorResult pl_factor_chain_eval(PL_FactorChain* chain,
                                     const PL_AnalysisFrame* frame)
{
    PL_FactorResult r;
    if (chain == NULL) {
        chain_zero_result(&r);
        return r;
    }
    /* Ein Fehler (z. B. nach manuell gesetzten Slots) fuehrt zu valid == 0. */
    (void)pl_factor_combine_eval(chain->slots, chain->nslots, frame, &r);
    return r;
}
