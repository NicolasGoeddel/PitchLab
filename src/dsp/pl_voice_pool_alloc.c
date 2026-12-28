/*
 * PitchLab - Voice-Pool: portamento, single-voice allocation & overrides
 * (WP-121 Stage 3 split from monolithic pl_voice_pool.c).
 */

#include "pl_voice_pool_internal.h"

float pl_vp_voice_current_factor(const PL_VoicePool* pool, int v)
{
    float f = pl_voice_pool_get_smoothed_factor(pool, v);
    if (!isfinite(f) || f <= 0.0f)
        f = pool->voices[v].factor;
    if (!isfinite(f) || f <= 0.0f)
        f = 1.0f;
    return f;
}

/* Traegt eine losgelassene Note als Glide-Quelle ein. Vorhandener Eintrag
 * derselben Note wird ersetzt, sonst ein freier Slot, sonst der aelteste.
 * Feste Tabelle -> keine Allokation, kein Lock. */
void pl_vp_recent_record(PL_VoicePool* pool, int note, float curMidi,
                               float factor)
{
    int i, slot = -1;
    float oldest = -1.0f;

    if (pool == NULL || note < 0 || note > 127)
        return;
    if (!isfinite(factor) || factor <= 0.0f)
        factor = 1.0f;
    if (!isfinite(curMidi) || curMidi < 0.0f)
        curMidi = (float)note;

    for (i = 0; i < PL_MAX_VOICES; ++i) {
        if (pool->recent[i].valid && pool->recent[i].note == note) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            if (!pool->recent[i].valid) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        slot = 0;
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            if (pool->recent[i].ageMs > oldest) {
                oldest = pool->recent[i].ageMs;
                slot = i;
            }
        }
    }

    pool->recent[slot].valid    = 1;
    pool->recent[slot].note     = note;
    pool->recent[slot].curMidi  = curMidi;
    pool->recent[slot].factor   = factor;
    pool->recent[slot].ageMs    = 0.0f;
    pool->recent[slot].consumed = 0;
}

/* WP-119: entfernt einen frisch eingetragenen recent[]-Geist derselben Note.
 * Wird eine Note nahtlos wiederaufgenommen, hat sie den Pool nie verlassen;
 * ein 0-ms-Eintrag wuerde sonst Nachbarstimmen im naechsten Akkord faelschlich
 * als Portamento-Quelle dienen. */
void pl_vp_recent_invalidate_note(PL_VoicePool* pool, int note)
{
    int i;
    if (pool == NULL) return;
    for (i = 0; i < PL_MAX_VOICES; ++i) {
        PL_RecentNote* rn = &pool->recent[i];
        if (rn->valid && rn->note == note && rn->ageMs <= PL_SAME_NOTE_REATTACH_MS) {
            rn->valid = 0;
            rn->consumed = 0;
        }
    }
}

/* Nach einer Pause (> 40 ms) beginnt ein neuer Akkord-Cluster: die
 * Verbrauchsmarken werden zurueckgesetzt, damit der naechste Akkord wieder
 * 1:1 gepaart wird (C-E-G -> F-A-C -> G-B-D). */
void pl_vp_recent_new_cluster(PL_VoicePool* pool)
{
    int i;
    if (pool == NULL)
        return;
    if (pool->chordClusterAgeMs <= PL_PORTAMENTO_CLUSTER_MS)
        return;
    for (i = 0; i < PL_MAX_VOICES; ++i)
        pool->recent[i].consumed = 0;
    pool->usedActiveMask = 0u;
    pool->chordClusterAgeMs = 0.0f;
}

/* Lexikographischer Kandidatenvergleich: unverbraucht vor verbraucht, dann
 * kleinster Notenabstand, dann kleinste Alterung, dann Typ (gehalten vor
 * gerade losgelassen), dann kleinster Index (Determinismus). */
static int pool_candidate_better(int consumed, int dist, float age, int kind,
                                 int idx, int bestConsumed, int bestDist,
                                 float bestAge, int bestKind, int bestIdx)
{
    if (bestIdx < 0)
        return 1;
    if (consumed != bestConsumed)
        return consumed < bestConsumed;
    if (dist != bestDist)
        return dist < bestDist;
    if (age < bestAge)
        return 1;
    if (age > bestAge)
        return 0;
    if (kind != bestKind)
        return kind < bestKind;
    return idx < bestIdx;
}

/* Naechstgelegene Portamento-Quelle fuer `newNote`. Liefert deren aktuellen
 * Faktor (Startpunkt des Glides) oder `targetFactor` (kein Glide). Markiert
 * die gewaehlte Quelle als verbraucht (1-to-1-Akkordpaarung). */
float pl_vp_find_portamento_start_factor(PL_VoicePool* pool, int newNote,
                                               float targetFactor,
                                               float* srcMidiOut)
{
    int v, i;
    int mode;
    int bestConsumed = 1;
    int bestDist = 0;
    int bestKind = 0;
    int bestIdx = -1;
    float bestAge = 0.0f;
    float bestFactor = targetFactor;
    float bestMidi = -1.0f;
    /* WP-100d: Alter des juengsten Quell-Clusters (0 = gehaltener Akkord,
     * sonst Minimum aus recent[]) - aeltere Geister werden gefiltert. */
    float minSourceAge = -1.0f;

    if (srcMidiOut != NULL)
        *srcMidiOut = -1.0f;
    if (pool == NULL || newNote < 0 || newNote > 127)
        return targetFactor;
    mode = pool->portamentoMode;
    if (mode < 0 || pool->glideMs <= 0.0f)
        return targetFactor;

    /* (1) Gehaltene/klingende Stimmen (ausser der neuen Note selbst). */
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        int consumed, dist;
        if (vo->state != PL_VOICE_ACTIVE && vo->state != PL_VOICE_PRIMING)
            continue;
        /* WP-100: Eine mehrstimmige Unison-Note zaehlt im 1:1-Chord-Portamento
         * als EINE Quelle, niemals als K Duplikate. In Off (1x) ist isClone
         * immer 0 -> exakt das Bestandsverhalten. */
        if (vo->isClone)
            continue;
        /* WP-100c: Stimmen aus demselben Akkord-Anschlag (< 40 ms alt) sind
         * Geschwister, keine vorher gehaltenen Portamento-Quellen. */
        if (vo->activeAgeMs < PL_PORTAMENTO_CLUSTER_MS)
            continue;
        if (vo->note < 0)
            continue;
        /* WP-100d: Ein gehaltener Akkord (auch wenn er die neue Note selbst
         * enthaelt) ist der juengste Quell-Cluster. */
        minSourceAge = 0.0f;
        if (vo->note == newNote)
            continue;
        dist = vo->note - newNote;
        if (dist < 0)
            dist = -dist;
        consumed = (pool->usedActiveMask & (1u << v)) ? 1 : 0;
        if (pool_candidate_better(consumed, dist, 0.0f, 0, v,
                                  bestConsumed, bestDist, bestAge,
                                  bestKind, bestIdx)) {
            bestConsumed = consumed;
            bestDist     = dist;
            bestAge      = 0.0f;
            bestKind     = 0;
            bestIdx      = v;
            bestFactor   = pl_vp_voice_current_factor(pool, v);
            /* Mitten im Glide zaehlt die aktuelle Zwischenlage der Quelle. */
            bestMidi     = (vo->glideCurMidi >= 0.0f)
                               ? vo->glideCurMidi : (float)vo->note;
        }
    }

    /* WP-100d: Ohne gehaltene Quelle bestimmt der zuletzt losgelassene Akkord
     * (kleinstes recent[]-Alter) den juengsten Quell-Cluster. */
    if (minSourceAge < 0.0f) {
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            const PL_RecentNote* rn = &pool->recent[i];
            if (!rn->valid || rn->note < 0 || rn->note > 127)
                continue;
            if (minSourceAge < 0.0f || rn->ageMs < minSourceAge)
                minSourceAge = rn->ageMs;
        }
    }

    /* (2) Kuerzlich losgelassene Noten. */
    for (i = 0; i < PL_MAX_VOICES; ++i) {
        const PL_RecentNote* rn = &pool->recent[i];
        int consumed, dist;
        if (!rn->valid || rn->note < 0 || rn->note > 127)
            continue;
        /* WP-100c: Overlap (0 ms) gleitet NUR bei echter Ueberlappung, nie aus
         * einer bereits losgelassenen Note. 1..500 ms prueft die exakte Luecke,
         * Always (501) akzeptiert jede Pause. */
        if (mode == PL_PORTAMENTO_OVERLAP)
            continue;
        if (mode > 0 && mode < PL_PORTAMENTO_ALWAYS
            && rn->ageMs > (float)mode)
            continue;
        /* WP-100d: Nur der juengste Quell-Cluster (gehaltene Stimmen oder der
         * zuletzt losgelassene Akkord innerhalb von 40 ms) darf als Portamento-
         * Quelle dienen. Verhindert, dass alte Geister aus frueheren Takten
         * mit dist==0 das Gleiten in Akkord-Schleifen und Melodien verhindern. */
        if (minSourceAge >= 0.0f
            && rn->ageMs > minSourceAge + PL_PORTAMENTO_CLUSTER_MS)
            continue;
        dist = rn->note - newNote;
        if (dist < 0)
            dist = -dist;
        consumed = rn->consumed ? 1 : 0;
        if (pool_candidate_better(consumed, dist, rn->ageMs, 1, i,
                                  bestConsumed, bestDist, bestAge,
                                  bestKind, bestIdx)) {
            bestConsumed = consumed;
            bestDist     = dist;
            bestAge      = rn->ageMs;
            bestKind     = 1;
            bestIdx      = i;
            bestFactor   = rn->factor;
            bestMidi     = (rn->curMidi >= 0.0f) ? rn->curMidi
                                                 : (float)rn->note;
        }
    }

    if (bestIdx < 0)
        return targetFactor;
    if (srcMidiOut != NULL)
        *srcMidiOut = bestMidi;

    if (bestKind == 0)
        pool->usedActiveMask |= (1u << bestIdx);
    else
        pool->recent[bestIdx].consumed = 1;

    if (!isfinite(bestFactor) || bestFactor <= 0.0f)
        bestFactor = targetFactor;
    return bestFactor;
}

void pl_voice_pool_set_portamento_mode(PL_VoicePool* pool, int mode)
{
    if (pool == NULL)
        return;
    if (mode < PL_PORTAMENTO_OFF)    mode = PL_PORTAMENTO_OFF;
    if (mode > PL_PORTAMENTO_ALWAYS) mode = PL_PORTAMENTO_ALWAYS;
    pool->portamentoMode = mode;
}

int pl_voice_pool_get_portamento_mode(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->portamentoMode : PL_PORTAMENTO_OFF;
}

void pl_voice_pool_tick_recent(PL_VoicePool* pool, float dtMs)
{
    int i;
    if (pool == NULL || !isfinite(dtMs) || !(dtMs > 0.0f))
        return;

    pool->chordClusterAgeMs += dtMs;
    if (pool->chordClusterAgeMs > 1.0e6f)
        pool->chordClusterAgeMs = 1.0e6f;

    for (i = 0; i < PL_MAX_VOICES; ++i) {
        PL_Voice* vo = &pool->voices[i];
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) {
            vo->activeAgeMs += dtMs;
            if (vo->activeAgeMs > 1.0e6f)
                vo->activeAgeMs = 1.0e6f;
        } else if (vo->state == PL_VOICE_RELEASING) {
            vo->releaseAgeMs += dtMs;
            if (vo->releaseAgeMs > 1.0e6f)
                vo->releaseAgeMs = 1.0e6f;
        }
        if (!pool->recent[i].valid)
            continue;
        pool->recent[i].ageMs += dtMs;
        if (pool->recent[i].ageMs > 1.0e6f)
            pool->recent[i].ageMs = 1.0e6f;
    }
}

/* ------------------------------------------------------------------------- */
/*                          Stimmen-Allokation                               */
/* ------------------------------------------------------------------------- */

void pl_vp_clear_voice_identity(PL_Voice* vo)
{
    if (vo == NULL) return;
    vo->voiceChannel = 0;
    vo->voiceNoteId = 0;
    vo->exprTuneTarget = 0.0f;
    vo->exprTuneCur = 0.0f;
    vo->pendingVoiceChannel = 0;
    vo->pendingVoiceNoteId = 0;
    vo->pendingExprTune = 0.0f;
}

/* WP-87b: identity matching helper.  For legacy (channel 0, noteId 0) this
 * is exactly the old note-only comparison, so existing behaviour is
 * bit-identical. */
int pl_vp_voice_matches_id(const PL_Voice* vo, int note, int channel, int32_t noteId)
{
    if (vo == NULL) return 0;
    if (noteId > 0) return vo->voiceNoteId == noteId;
    if (channel > 0) return vo->voiceChannel == channel && (note < 0 || vo->note == note);
    return note >= 0 && vo->note == note;
}

int pl_vp_voice_pending_matches_id(const PL_Voice* vo, int note, int channel, int32_t noteId)
{
    if (vo == NULL) return 0;
    if (noteId > 0) return vo->pendingVoiceNoteId == noteId;
    if (channel > 0)
        return vo->pendingVoiceChannel == channel && (note < 0 || vo->pendingNote == note);
    return note >= 0 && vo->pendingNote == note;
}

static float vp_clamp_tune_semis(float semis)
{
    if (!isfinite(semis)) return 0.0f;
    if (semis < -96.0f) return -96.0f;
    if (semis > 96.0f) return 96.0f;
    return semis;
}

int pl_voice_pool_note_on(PL_VoicePool* pool, int note, float factor)
{
    return pl_voice_pool_note_on_vel(pool, note, 127, factor);
}

int pl_vp_note_on_vel_ex(PL_VoicePool* pool, int note, int velocity, float factor,
                               int* reusedOut)
{
    return pl_vp_note_on_vel_id_ex(pool, note, velocity, factor, 0, 0, 0.0f, reusedOut);
}

int pl_vp_note_on_vel_id_ex(PL_VoicePool* pool, int note, int velocity, float factor, int channel,
                            int32_t noteId, float initTuneSemis, int* reusedOut)
{
    int v, freeV = -1, stealV = -1;
    unsigned long long bestOrder = 0;
    float bestGain = 0.0f;
    int maxV;
    int vel;
    const int legacy = (channel == 0 && noteId == 0) ? 1 : 0;
    const float initTune = vp_clamp_tune_semis(initTuneSemis);

    if (reusedOut != NULL) *reusedOut = 0;
    if (pool == NULL)
        return -1;
    maxV = pl_vp_effective_max(pool);
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);

    /* WP-92: Nach einer Pause beginnt ein neuer Akkord-Cluster; die
     * Verbrauchsmarken der Glide-Quellen werden dann zurueckgesetzt. */
    if (pool->portamentoMode >= 0)
        pl_vp_recent_new_cluster(pool);

    /* (a1) gleiche Note/Identitaet bereits vorhanden -> wiederverwenden. */
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        const int activeMatch = (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
                                    ? pl_vp_voice_matches_id(vo, note, channel, noteId)
                                    : 0;
        const int stealMatch = (vo->state == PL_VOICE_STEALING)
                                   ? pl_vp_voice_pending_matches_id(vo, note, channel, noteId)
                                   : 0;
        if (activeMatch || stealMatch) {
            if (stealMatch) {
                vo->pendingFactor = factor;
                vo->pendingVelocity = vel;
                vo->pendingIsHeldVoice = 0;
                vo->pendingVoiceChannel = channel;
                vo->pendingVoiceNoteId = noteId;
                vo->pendingExprTune = initTune;
            } else {
                vo->factor = factor;
                vo->velocity = vel;
                vo->polyAftertouch = 0.0f;
                vo->isHeldVoice = 0;
                vo->voiceChannel = channel;
                vo->voiceNoteId = noteId;
                vo->exprTuneTarget = initTune;
                if (vo->gain <= 0.0f) vo->exprTuneCur = initTune;
                if (vo->envStage == PL_ENV_LEGACY)
                    vo->envStage = PL_ENV_SUSTAIN;
                if (vo->gain <= 0.0f) {
                    vo->voiceAtCur = 0.0f;
                    vo->exprGainCur = pl_vp_compute_vel_gain(
                        vel, PL_ATOMIC_LOAD_RLX(&pool->velocityDepth));
                }
            }
            if (reusedOut != NULL) *reusedOut = 1;
            return v;
        }
    }

    /* (a2) WP-119: kurz ausklingende Stimme nahtlos uebernehmen. Legacy
     * matches by note only; CLAP matches releasing slots of the same note
     * and assigns its noteId/identity; MPE matches (channel, note). */
    {
        const int maxRelSamp = pl_vp_reattach_max_samples(pool);
        int reattachV = -1;
        for (v = 0; v < maxV; v++) {
            const PL_Voice* vo = &pool->voices[v];
            int match;
            if (legacy) {
                match = pl_vp_can_reattach_same_note(pool, vo, note, maxRelSamp);
            } else if (noteId > 0) {
                match = (vo->state == PL_VOICE_RELEASING && vo->note == note &&
                         vo->releaseSamples <= maxRelSamp && vo->gain > 1.0e-4f)
                            ? 1
                            : 0;
            } else {
                match = (vo->state == PL_VOICE_RELEASING && vo->voiceChannel == channel &&
                         vo->note == note && vo->releaseSamples <= maxRelSamp && vo->gain > 1.0e-4f)
                            ? 1
                            : 0;
            }
            if (!match) continue;
            if (reattachV < 0 || vo->gain > pool->voices[reattachV].gain + 1.0e-6f ||
                (fabsf(vo->gain - pool->voices[reattachV].gain) <= 1.0e-6f &&
                 vo->releaseSamples < pool->voices[reattachV].releaseSamples)) {
                reattachV = v;
            }
        }
        if (reattachV >= 0) {
            PL_Voice* vo = &pool->voices[reattachV];
            pl_vp_reattach_releasing(pool, vo, vel, factor);
            if (!legacy) {
                vo->voiceChannel = channel;
                vo->voiceNoteId = noteId;
                vo->exprTuneTarget = initTune;
                vo->exprTuneCur = initTune;
            }
            pl_vp_recent_invalidate_note(pool, note);
            if (reusedOut != NULL) *reusedOut = 1;
            return reattachV;
        }
    }

    /* (b) freie Stimme (erste, FIFO-Reihenfolge). */
    for (v = 0; v < maxV; v++) {
        if (pool->voices[v].state == PL_VOICE_IDLE) {
            freeV = v;
            break;
        }
    }

    if (freeV >= 0) {
        PL_Voice* vo = &pool->voices[freeV];
        float startMidi = -1.0f;
        /* WP-92: Startpunkt eines polyphonen Portamento-Glides. Ohne Modus
         * oder ohne Kandidat ist das exakt `factor` (Bestandsverhalten). */
        const float startFactor =
            pl_vp_find_portamento_start_factor(pool, note, factor, &startMidi);

        vo->note = note;
        vo->pendingNote = -1;
        vo->factor = factor;
        vo->pendingFactor = factor;
        vo->startFactor = startFactor;
        vo->pendingStartFactor = startFactor;
        /* WP-87b: identity & snapped per-voice tuning (zero attack pitch lag). */
        vo->voiceChannel = channel;
        vo->voiceNoteId = noteId;
        vo->exprTuneTarget = initTune;
        vo->exprTuneCur = initTune;
        vo->pendingVoiceChannel = 0;
        vo->pendingVoiceNoteId = 0;
        vo->pendingExprTune = initTune;
        /* Portamento: die Engine schiebt diese gebrochene MIDI-Lage pro Frame
         * Richtung Ziel und rechnet daraus den Basis-Faktor. */
        vo->glideCurMidi = startMidi;
        vo->glideCurFactor = startFactor;
        vo->pendingGlideCurMidi = startMidi;
        vo->velocity = vel;
        vo->pendingVelocity = vel;
        vo->polyAftertouch = 0.0f;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = pl_vp_compute_vel_gain(
            vel, PL_ATOMIC_LOAD_RLX(&pool->velocityDepth));
        vo->activeAgeMs = 0.0f;                /* WP-100c: frisch geboren */
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        vo->gain = 0.0f;                       /* Attack-Blende startet bei 0 */
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        vo->envStage = PL_ENV_ATTACK;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->envRelStart = 0.0f;
        vo->envRelStep = 0.0f;
        vo->startOrder = ++pool->orderCounter;
        /* Vorher benutzte Stimmen sauber zuruecksetzen, damit keine alten
         * PSOLA/PSYNC/LPC/Vocoder-Reste in das Priming-/Fade-Fenster lecken. */
        if (vo->ranSinceReset) {
            pl_vp_reset_dsp_state(pool, vo, startFactor);
        } else {
            memset(vo->apX1, 0, sizeof(vo->apX1));
            memset(vo->apY1, 0, sizeof(vo->apY1));
            pl_vp_reset_all_factors(vo, startFactor);
            /* WP-101b: frische Stimme -> Eingangsblende scharf schalten. */
            vo->inFadePos = 0;
            /* WP-87b polish: warm shared LPC skips the 200-ms pre-roll. */
            pl_vp_init_formant_path(pool, vo);
        }
        if (pool->primeSamples > 0 && vo->ranSinceReset) {
            vo->state = PL_VOICE_PRIMING;
            vo->primeRemaining = pool->primeSamples;
        } else {
            vo->state = PL_VOICE_ACTIVE;
            vo->primeRemaining = 0;
            vo->gainInc = vo->attackInc;   /* Kaltstart-/frische Blende */
        }
        return freeV;
    }

    /* (c) keine freie Stimme: zuerst ausklingende Stimmen (RELEASING bzw.
     * verwaiste STEALING), erst danach gehaltene Stimmen — innerhalb jeder
     * Klasse quietest-first, bei Gleichstand oldest-first (analog zu
     * pool_pick_victim_primary im Unison-Pfad). */
    {
        int bestIsRel = -1;
        for (v = 0; v < maxV; v++) {
            PL_Voice* vo = &pool->voices[v];
            const int isRel = (vo->state == PL_VOICE_RELEASING ||
                               (vo->state == PL_VOICE_STEALING && vo->pendingNote < 0))
                                  ? 1
                                  : 0;
            if (stealV < 0 || isRel > bestIsRel ||
                (isRel == bestIsRel &&
                 (vo->gain < bestGain - 1e-6f ||
                  (fabsf(vo->gain - bestGain) <= 1e-6f && vo->startOrder < bestOrder)))) {
                stealV = v;
                bestIsRel = isRel;
                bestGain = vo->gain;
                bestOrder = vo->startOrder;
            }
        }
    }

    if (stealV < 0)
        return -1; /* Unerreichbar: maxVoices >= 1 garantiert mind. eine Stimme. */

    {
        PL_Voice* vo = &pool->voices[stealV];
        float startMidi = -1.0f;
        /* WP-92: Die verdraengte Note bleibt als Glide-Quelle erhalten
         * (sie bekommt kein eigenes Note-Off). */
        if (vo->note >= 0) {
            pl_vp_recent_record(pool, vo->note,
                               (vo->glideCurMidi >= 0.0f)
                                   ? vo->glideCurMidi : (float)vo->note,
                               pl_vp_voice_current_factor(pool, stealV));
        }
        vo->pendingNote = note;
        vo->pendingFactor = factor;
        /* WP-92: Auch beim Steal den Glide-Startpunkt bestimmen; gesetzt wird
         * er erst, wenn die alte Stimme ausgeblendet ist (kein Vorlauf-Glide
         * waehrend der 20-ms-Steal-Blende). Ohne Modus = pendingFactor. */
        vo->pendingStartFactor =
            pl_vp_find_portamento_start_factor(pool, note, factor, &startMidi);
        vo->pendingGlideCurMidi = startMidi;
        vo->pendingVelocity = vel;
        vo->pendingIsHeldVoice = 0;
        vo->pendingVoiceChannel = channel;
        vo->pendingVoiceNoteId = noteId;
        vo->pendingExprTune = initTune;
        vo->state = PL_VOICE_STEALING;         /* 20-ms-Fade-out, dann Uebernahme */
        vo->startOrder = ++pool->orderCounter; /* gilt als "neu" fuer weitere Steals */
    }
    return stealV;
}

int pl_voice_pool_note_on_vel(PL_VoicePool* pool, int note, int velocity, float factor)
{
    return pl_vp_note_on_vel_ex(pool, note, velocity, factor, NULL);
}

/* ------------------------------------------------------------------------- */
/*        WP-100: Unison-Allokation, Clone-First-Stealing, Reconciler        */
/* ------------------------------------------------------------------------- */


int pl_voice_pool_hold_note(PL_VoicePool* pool, int note, float factor)
{
    int v, nV;

    if (pool == NULL || note < 0 || note > 127)
        return -1;
    nV = pl_vp_effective_max(pool);
    if (nV < 1)
        nV = 1;

    /* (a) Note klingt bereits -> nur Ziel-Faktor nachziehen (Glide). */
    for (v = 0; v < nV; v++) {
        PL_Voice* vo = &pool->voices[v];
        if (vo->note == note
            && (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)) {
            vo->factor = factor;
            vo->startFactor = factor;   /* WP-92: gehaltene Note snappt */
            vo->glideCurMidi = -1.0f;   /* FREE: kein Noten-Portamento */
            vo->glideCurFactor = factor;
            vo->isHeldVoice = 1;
            vo->envStage = PL_ENV_LEGACY;
            pl_vp_clear_voice_identity(vo);
            return v;
        }
    }

    /* (b) Erste freie Stimme; im Ein-Stimmen-Modus ist das Stimme 0. Gibt es
     * keine freie Stimme, wird Stimme 0 uebernommen (FREE betreibt genau
     * eine Stimme). */
    v = -1;
    {
        int k;
        for (k = 0; k < nV; k++) {
            if (pool->voices[k].state == PL_VOICE_IDLE) {
                v = k;
                break;
            }
        }
    }
    if (v < 0)
        v = 0;

    {
        PL_Voice* vo = &pool->voices[v];
        /* Ausklingende (RELEASING/STEALING) Stimme wird OHNE neue Blende
         * uebernommen: der aktuelle Gain bleibt, damit nach Panik/All-Notes-Off
         * keine Luecke entsteht. */
        const int reuse = (vo->state == PL_VOICE_RELEASING
                           || vo->state == PL_VOICE_STEALING);

        vo->note          = note;
        vo->pendingNote   = -1;
        vo->factor        = factor;
        vo->pendingFactor = factor;
        vo->startFactor   = factor;   /* WP-92: Snap, kein Portamento */
        vo->pendingStartFactor = factor;
        vo->glideCurMidi  = -1.0f;
        vo->glideCurFactor = factor;
        vo->pendingGlideCurMidi = -1.0f;
        pl_vp_clear_voice_identity(vo);
        vo->velocity      = 127;
        vo->pendingVelocity = 127;
        vo->isHeldVoice   = 1;
        vo->pendingIsHeldVoice = 1;
        vo->envStage      = PL_ENV_LEGACY;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->releaseSamples = 0;
        vo->envRelStart   = 0.0f;
        vo->envRelStep    = 0.0f;
        if (!reuse) {
            vo->gain = 0.0f;
            vo->polyAftertouch = 0.0f;
            vo->voiceAtCur = 0.0f;
            vo->exprGainCur = 1.0f;
            memset(vo->apX1, 0, sizeof(vo->apX1));
            memset(vo->apY1, 0, sizeof(vo->apY1));
            vo->startOrder = ++pool->orderCounter;
            /* WP-87b polish: fresh FREE/REFERENCE slot starts LPC-direct when
             * the shared analysis is already warm. */
            pl_vp_init_formant_path(pool, vo);
        } else if (vo->gain > 1.0f) {
            vo->gain = 1.0f;
        }
        vo->gainInc       = vo->attackInc;
        vo->state         = PL_VOICE_ACTIVE;
        vo->primeRemaining = 0;
        /* Faktor-Snap: die gehaltene Note steht sofort auf ihrem Ziel. Nur die
         * Amplitude blendet (bei einer freien Stimme) ein. */
        pl_vp_reset_all_factors(vo, factor);
        return v;
    }
}

/* WP-81a: slot-genaue Aktivierung fuer feste Harmonie-Rollen. */
int pl_voice_pool_activate_slot(PL_VoicePool* pool, int voice, int note,
                                int velocity, float factor)
{
    PL_Voice* vo;
    int maxV, vel, reuse, useAdsr;

    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES
        || note < 0 || note > 127)
        return -1;
    maxV = pl_vp_effective_max(pool);
    if (voice >= maxV)
        return -1;
    if (!isfinite(factor) || factor <= 0.0f)
        factor = 1.0f;
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);

    vo = &pool->voices[voice];
    useAdsr = (PL_ATOMIC_LOAD_RLX(&pool->harmonyEnvEnabled) != 0
               && !pl_vp_env_is_default(pool)) ? 1 : 0;

    /* WP-81a Smooth-Fix: eine bereits klingende (oder vorbereitende) Rolle
     * auch bei GEAENDERTER Zielnote in-place nachziehen. Kein gain-Reset, kein
     * DSP-Ringpuffer-Reset, kein erneutes Priming: die Stimme bleibt hoerbar
     * und der neue Faktor folgt der Glide-Glaettung. Ein harter Klick bzw.
     * eine ~30-ms-Luecke beim diatonischen Notenwechsel entsteht so nicht. */
    if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) {
        vo->note            = note;
        vo->pendingNote     = -1;
        vo->factor          = factor;
        vo->pendingFactor   = factor;
        /* Harmonizer-Rollen sind kein Noten-Portamento. Der geglaettete
         * Basis-Faktor (glideCurFactor) bleibt bewusst stehen: WP-99b laesst
         * Offset-Aenderungen mit Glide laufen, statt sie zu snappen. */
        vo->glideCurMidi    = -1.0f;
        vo->velocity        = vel;
        vo->pendingVelocity = vel;
        /* WP-114c: Legato-Akkordwechsel lassen Gain und ADSR-Stadium stehen.
         * Beim Wechsel von Legacy auf ADSR bleibt die laufende Stimme auf
         * Sustain-Niveau statt auf 0 zurueckzufallen. */
        vo->isHeldVoice     = useAdsr ? 0 : 1;
        if (useAdsr) {
            if (vo->envStage == PL_ENV_LEGACY)
                vo->envStage = PL_ENV_SUSTAIN;
        } else {
            vo->envStage = PL_ENV_LEGACY;
        }
        return voice;
    }
    if (vo->state == PL_VOICE_STEALING && vo->pendingNote == note) {
        vo->pendingFactor = factor;
        vo->pendingVelocity = vel;
        vo->pendingIsHeldVoice = useAdsr ? 0 : 1;
        return voice;
    }

    reuse = (vo->state == PL_VOICE_RELEASING || vo->state == PL_VOICE_STEALING);

    vo->note            = note;
    vo->pendingNote     = -1;
    vo->factor          = factor;
    vo->pendingFactor   = factor;
    vo->velocity        = vel;
    vo->pendingVelocity = vel;
    vo->polyAftertouch  = 0.0f;
    vo->isHeldVoice     = useAdsr ? 0 : 1;
    vo->pendingIsHeldVoice = useAdsr ? 0 : 1;
    vo->envStage        = useAdsr ? PL_ENV_ATTACK : PL_ENV_LEGACY;
    vo->envPreRelStage = PL_ENV_LEGACY;
    vo->releaseAgeMs = 0.0f;
    vo->releaseSamples = 0;
    vo->envRelStart     = 0.0f;
    vo->envRelStep      = 0.0f;

    if (!reuse) {
        vo->gain = 0.0f;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = 1.0f;
        memset(vo->apX1, 0, sizeof(vo->apX1));
        memset(vo->apY1, 0, sizeof(vo->apY1));
        vo->startOrder = ++pool->orderCounter;
        /* WP-92: Ein Rollenwechsel ist kein Portamento -> Start = Ziel. */
        vo->startFactor = factor;
        vo->pendingStartFactor = factor;
        vo->glideCurMidi = -1.0f;
        vo->glideCurFactor = factor;
        vo->pendingGlideCurMidi = -1.0f;
        if (vo->ranSinceReset)
            pl_vp_reset_dsp_state(pool, vo, factor);
        else {
            pl_vp_reset_all_factors(vo, factor);
            /* WP-101b: frische Harmoniestimme -> Eingangsblende scharf. */
            vo->inFadePos = 0;
            /* WP-87b polish: warm shared LPC skips the 200-ms pre-roll. */
            pl_vp_init_formant_path(pool, vo);
        }

        if (pool->primeSamples > 0 && vo->ranSinceReset) {
            vo->state = PL_VOICE_PRIMING;
            vo->primeRemaining = pool->primeSamples;
        } else {
            vo->state = PL_VOICE_ACTIVE;
            vo->primeRemaining = 0;
            vo->gainInc = vo->attackInc;
        }
    } else {
        /* Ausklingende Stimme ohne neue Blende uebernehmen; der Faktor folgt
         * der normalen Glide-Glaettung (kein harter Sprung). */
        if (vo->gain < 0.0f) vo->gain = 0.0f;
        if (vo->gain > 1.0f) vo->gain = 1.0f;
        vo->state = PL_VOICE_ACTIVE;
        vo->primeRemaining = 0;
        vo->gainInc = vo->attackInc;
    }
    return voice;
}

void pl_voice_pool_retrigger_harmony_slots(PL_VoicePool* pool,
                                           uint16_t slotMask)
{
    int v;

    if (pool == NULL || slotMask == 0u)
        return;
    if (PL_ATOMIC_LOAD_RLX(&pool->harmonyEnvEnabled) == 0
        || pl_vp_env_is_default(pool))
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        PL_Voice* vo;
        if ((slotMask & (uint16_t)(1u << v)) == 0u)
            continue;
        vo = &pool->voices[v];
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
            pl_vp_trigger_harmony_reattack(pool, vo);
    }
}

void pl_voice_pool_release_slot(PL_VoicePool* pool, int voice)
{
    PL_Voice* vo;
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return;
    vo = &pool->voices[voice];
    if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING
        || vo->state == PL_VOICE_STEALING) {
        vo->pendingNote = -1;
        vo->polyAftertouch = 0.0f;
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        pl_vp_begin_release(pool, vo);
        vo->state = PL_VOICE_RELEASING;
    }
}

/* Stimmen-Uebernahme (WP-49): siehe Header. Kein neues Einschwingen, kein
 * Fade-out - nur Note und Ziel-Faktor auf die laufende Stimme. */
int pl_voice_pool_takeover_note(PL_VoicePool* pool, int note, float factor)
{
    return pl_voice_pool_takeover_note_vel(pool, note, 127, factor);
}

int pl_voice_pool_takeover_note_vel(PL_VoicePool* pool, int note, int velocity,
                                    float factor)
{
    int v, maxV;
    int vel;
    if (pool == NULL || note < 0 || note > 127)
        return -1;
    maxV = pl_vp_effective_max(pool);
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);

    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        int   oldNote;
        float oldMidi;
        int   wasReleasing;
        float oldReleaseAgeMs;
        int   allowPortamento;

        if (vo->state == PL_VOICE_IDLE)
            continue;

        /* WP-92: Die uebernommene Note bleibt als Glide-Quelle erhalten. */
        oldNote = vo->note;
        oldMidi = (vo->glideCurMidi >= 0.0f) ? vo->glideCurMidi
                                             : (float)oldNote;
        if (oldNote >= 0) {
            pl_vp_recent_record(pool, oldNote, oldMidi,
                               pl_vp_voice_current_factor(pool, v));
        }

        /* WP-100c: echte Ueberlappung (ACTIVE/PRIMING) gleitet immer; aus
         * einer gerade losgelassenen Stimme (RELEASING) nur im ms-Fenster;
         * Off (-1) nie und Overlap (0) nie aus einer losgelassenen Note. */
        wasReleasing = (vo->state == PL_VOICE_RELEASING);
        oldReleaseAgeMs = vo->releaseAgeMs;
        if (pool->portamentoMode < 0)
            allowPortamento = 0;
        else if (pool->portamentoMode >= PL_PORTAMENTO_ALWAYS)
            allowPortamento = 1;
        else if (wasReleasing)
            allowPortamento = (pool->portamentoMode > 0
                && oldReleaseAgeMs <= (float)pool->portamentoMode) ? 1 : 0;
        else
            allowPortamento = 1;

        /* Ausklingende Stimme (Note-Off bzw. Steal bereits eingeleitet):
         * ohne neue Blende uebernehmen. Der Gain bleibt, wo er ist, und
         * laeuft von dort mit der normalen Attack-Rampe weiter - so entsteht
         * weder ein Aussetzer noch ein Klick. */
        if (vo->state == PL_VOICE_RELEASING || vo->state == PL_VOICE_STEALING) {
            const int sameReatt = (wasReleasing && oldNote == note);
            if (vo->gain < 0.0f) vo->gain = 0.0f;
            if (vo->gain > 1.0f) vo->gain = 1.0f;
            vo->state = PL_VOICE_ACTIVE;
            vo->primeRemaining = 0;
            vo->releaseAgeMs = 0.0f;
            vo->releaseSamples = 0;
            vo->gainInc = (sameReatt && vo->gain < 1.0f && pool->primeFadeInc > 0.0f)
                              ? pool->primeFadeInc
                              : vo->attackInc;
            if (vo->envStage == PL_ENV_RELEASE) {
                if (sameReatt &&
                    (vo->envPreRelStage == PL_ENV_ATTACK || vo->envPreRelStage == PL_ENV_DECAY ||
                     vo->envPreRelStage == PL_ENV_SUSTAIN)) {
                    vo->envStage = vo->envPreRelStage;
                } else {
                    vo->envStage = PL_ENV_SUSTAIN;
                }
                vo->envRelStart = 0.0f;
                vo->envRelStep = 0.0f;
            }
        }
        /* ACTIVE/PRIMING: Zustand, Gain und Priming bleiben unveraendert. */

        vo->note          = note;
        vo->pendingNote   = -1;
        vo->factor        = factor;
        vo->pendingFactor = factor;
        vo->velocity      = vel;
        vo->pendingVelocity = vel;
        vo->polyAftertouch = 0.0f;
        vo->isHeldVoice   = 0;
        vo->pendingIsHeldVoice = 0;
        pl_vp_clear_voice_identity(vo);

        if (pool->glideMs <= 0.0f) {
            /* Kein Glide: Ziel sofort setzen. Die Engine folgt bei tau == 0
             * zwar ebenfalls sofort, aber erst am naechsten Analyse-Frame
             * (Hop); der Snap nimmt diese Hop-Verzoegerung aus dem
             * Spielgefuehl und aus der angezeigten Tonhoehe. */
            pl_vp_reset_all_factors(vo, factor);
            vo->startFactor = factor;       /* WP-92: keine Glide-Quelle */
            vo->glideCurMidi = -1.0f;
            vo->glideCurFactor = factor;
        } else {
            /* WP-92: Bei laufendem Glide ist der aktuelle Ist-Faktor der
             * Startpunkt. So kann ein spaeteres Priming-Ende den laufenden
             * Glide nicht auf einen veralteten Startpunkt zuruecksetzen. */
            vo->startFactor = pl_vp_voice_current_factor(pool, v);
            /* Portamento (Mono-Legato): Quelllage ist die alte Note bzw. die
             * laufende Zwischenlage der Stimme; die Engine schiebt sie pro
             * Frame auf die neue Zielnote. */
            if (allowPortamento && oldNote >= 0) {
                vo->glideCurMidi = oldMidi;
                vo->glideCurFactor = vo->startFactor;
            } else {
                vo->glideCurMidi = -1.0f;
                vo->glideCurFactor = vo->factor;
            }
        }
        return v;
    }
    return -1;
}

void pl_voice_pool_note_off(PL_VoicePool* pool, int note)
{
    int v;
    int maxV;
    if (pool == NULL)
        return;
    maxV = pl_vp_effective_max(pool);
    /* WP-100: ALLE Stimmen dieser Note freigeben (Primaer + alle Kopien).
     * Nur die Primaerstimme traegt sich in recent[] ein; in Off (1x) ist
     * isClone immer 0 -> exakt das Bestandsverhalten. */
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
            && vo->note == note) {
            /* WP-92: Die losgelassene Note wird zur Glide-Quelle (LEGATO: bis
             * 150 ms, ALWAYS: unbeschraenkt). Gespeichert wird die tatsaechlich
             * gehoerte Zwischenlage - ein Loslassen mitten im Glide setzt den
             * naechsten Glide also nahtlos fort. */
            if (!vo->isClone)
                pl_vp_recent_record(pool, note,
                                   (vo->glideCurMidi >= 0.0f)
                                       ? vo->glideCurMidi : (float)note,
                                   pl_vp_voice_current_factor(pool, v));
            vo->releaseAgeMs = 0.0f;
            vo->releaseSamples = 0;
            pl_vp_begin_release(pool, vo);
            vo->state = PL_VOICE_RELEASING;
            vo->polyAftertouch = 0.0f;
        } else if (vo->state == PL_VOICE_STEALING
                   && vo->pendingNote == note) {
            /* Steht die Note noch in der Steal-Warteschlange, wird sie
             * verworfen. */
            vo->pendingNote = -1;
            vo->pendingIsClone = 0;
            vo->pendingUnisonRank = 0;
            vo->pendingIsHeldVoice = 0;
            vo->pendingVoiceChannel = 0;
            vo->pendingVoiceNoteId = 0;
            vo->pendingExprTune = 0.0f;
        }
    }
    if (PL_ATOMIC_LOAD_RLX(&pool->unisonMode) != PL_UNISON_OFF) {
        pool->unisonFillTimerMs = 0.0f;
        pool->unisonFillPending = 1;
    }
}

void pl_voice_pool_note_off_expr(PL_VoicePool* pool, int note, int channel, int32_t noteId)
{
    int v;
    int maxV;
    if (pool == NULL) return;
    if (channel == 0 && noteId == 0) {
        pl_voice_pool_note_off(pool, note);
        return;
    }
    maxV = pl_vp_effective_max(pool);
    if (noteId == 0 && channel > 0) {
        /* Defensive oldest-only release when a wildcard note_id == -1 Note-Off
         * reaches the voice pool directly (e.g. >32 tracked voices): release
         * the oldest matching voice (and any unison clones with its identity)
         * so a freshly started overlapping note on the same key survives. */
        int bestV = -1;
        unsigned long long bestOrder = 0ull;
        for (v = 0; v < maxV; v++) {
            const PL_Voice* vo = &pool->voices[v];
            if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) && !vo->isClone &&
                pl_vp_voice_matches_id(vo, note, channel, 0)) {
                if (bestV < 0 || vo->startOrder < bestOrder) {
                    bestV = v;
                    bestOrder = vo->startOrder;
                }
            }
        }
        if (bestV >= 0) {
            const int32_t targetNid = pool->voices[bestV].voiceNoteId;
            const int targetNote = pool->voices[bestV].note;
            for (v = 0; v < maxV; v++) {
                PL_Voice* vo = &pool->voices[v];
                const int sameVoice =
                    (v == bestV) || (vo->isClone && vo->voiceChannel == channel &&
                                     vo->note == targetNote && vo->voiceNoteId == targetNid);
                if (sameVoice && (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)) {
                    if (!vo->isClone)
                        pl_vp_recent_record(pool, vo->note,
                                            (vo->glideCurMidi >= 0.0f) ? vo->glideCurMidi
                                                                       : (float)vo->note,
                                            pl_vp_voice_current_factor(pool, v));
                    vo->releaseAgeMs = 0.0f;
                    vo->releaseSamples = 0;
                    pl_vp_begin_release(pool, vo);
                    vo->state = PL_VOICE_RELEASING;
                    vo->polyAftertouch = 0.0f;
                }
            }
        } else {
            for (v = 0; v < maxV; v++) {
                PL_Voice* vo = &pool->voices[v];
                if (vo->state == PL_VOICE_STEALING &&
                    pl_vp_voice_pending_matches_id(vo, note, channel, 0)) {
                    vo->pendingNote = -1;
                    vo->pendingIsClone = 0;
                    vo->pendingUnisonRank = 0;
                    vo->pendingIsHeldVoice = 0;
                    vo->pendingVoiceChannel = 0;
                    vo->pendingVoiceNoteId = 0;
                    vo->pendingExprTune = 0.0f;
                    break;
                }
            }
        }
        if (PL_ATOMIC_LOAD_RLX(&pool->unisonMode) != PL_UNISON_OFF) {
            pool->unisonFillTimerMs = 0.0f;
            pool->unisonFillPending = 1;
        }
        return;
    }
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) &&
            pl_vp_voice_matches_id(vo, note, channel, noteId)) {
            if (!vo->isClone)
                pl_vp_recent_record(pool, vo->note,
                                    (vo->glideCurMidi >= 0.0f) ? vo->glideCurMidi : (float)vo->note,
                                    pl_vp_voice_current_factor(pool, v));
            vo->releaseAgeMs = 0.0f;
            vo->releaseSamples = 0;
            pl_vp_begin_release(pool, vo);
            vo->state = PL_VOICE_RELEASING;
            vo->polyAftertouch = 0.0f;
        } else if (vo->state == PL_VOICE_STEALING &&
                   pl_vp_voice_pending_matches_id(vo, note, channel, noteId)) {
            vo->pendingNote = -1;
            vo->pendingIsClone = 0;
            vo->pendingUnisonRank = 0;
            vo->pendingIsHeldVoice = 0;
            vo->pendingVoiceChannel = 0;
            vo->pendingVoiceNoteId = 0;
            vo->pendingExprTune = 0.0f;
        }
    }
    if (PL_ATOMIC_LOAD_RLX(&pool->unisonMode) != PL_UNISON_OFF) {
        pool->unisonFillTimerMs = 0.0f;
        pool->unisonFillPending = 1;
    }
}

void pl_voice_pool_set_voice_tuning_expr(PL_VoicePool* pool, int note, int channel, int32_t noteId,
                                         float tuneSemis, int snapNow)
{
    int v, maxV;
    const float tune = vp_clamp_tune_semis(tuneSemis);
    const int wildcardAll = (note < 0 && channel == 0 && noteId == 0) ? 1 : 0;
    if (pool == NULL) return;
    maxV = pl_vp_effective_max(pool);
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        const int activeState = (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING ||
                                 vo->state == PL_VOICE_RELEASING)
                                    ? 1
                                    : 0;
        if (activeState && (wildcardAll || pl_vp_voice_matches_id(vo, note, channel, noteId))) {
            if (snapNow != 0 || vo->activeAgeMs <= 0.0f) {
                vo->exprTuneTarget = tune;
                vo->exprTuneCur = tune;
            } else {
                vo->exprTuneTarget = tune;
            }
        }
        if (vo->state == PL_VOICE_STEALING &&
            (wildcardAll || pl_vp_voice_pending_matches_id(vo, note, channel, noteId))) {
            vo->pendingExprTune = tune;
        }
    }
}

void pl_voice_pool_set_voice_pressure_expr(PL_VoicePool* pool, int note, int channel,
                                           int32_t noteId, float pressure01)
{
    int v, maxV;
    const int wildcardAll = (note < 0 && channel == 0 && noteId == 0) ? 1 : 0;
    if (pool == NULL) return;
    if (!isfinite(pressure01) || pressure01 < 0.0f) pressure01 = 0.0f;
    if (pressure01 > 1.0f) pressure01 = 1.0f;
    maxV = pl_vp_effective_max(pool);
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING ||
             vo->state == PL_VOICE_RELEASING) &&
            (wildcardAll || pl_vp_voice_matches_id(vo, note, channel, noteId))) {
            vo->polyAftertouch = pressure01;
        }
    }
}

float pl_voice_pool_get_expr_tune_coef(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->exprTuneCoef : 0.0f;
}

void pl_voice_pool_all_off(PL_VoicePool* pool)
{
    int v;
    int maxV;
    if (pool == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&pool->channelPressure, 0.0f);
    maxV = pl_vp_effective_max(pool);
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        vo->pendingNote = -1;
        vo->pendingIsClone = 0;
        vo->pendingUnisonRank = 0;
        vo->polyAftertouch = 0.0f;
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_STEALING
            || vo->state == PL_VOICE_PRIMING) {
            /* WP-92: All-Notes-Off loescht die Recent-History NICHT, sondern
             * traegt die klingenden Noten als Glide-Quellen ein. So bleibt
             * ein "Always"-Glide nach einer Panik moeglich. */
            if (vo->note >= 0 && vo->state != PL_VOICE_STEALING)
                pl_vp_recent_record(pool, vo->note,
                                   (vo->glideCurMidi >= 0.0f)
                                       ? vo->glideCurMidi
                                       : (float)vo->note,
                                   pl_vp_voice_current_factor(pool, v));
            vo->releaseAgeMs = 0.0f;
            vo->releaseSamples = 0;
            pl_vp_begin_release(pool, vo);
            vo->state = PL_VOICE_RELEASING;
        }
        pl_vp_clear_voice_identity(vo);
    }
}

/* WP-46 Schritt 5: externer Faktor-Override. Neutrale Loeschung setzt
 * valid = 0 und einen harmlosen Wert; das Feld wird dann nicht gelesen. */
void pl_voice_pool_set_factor_override(PL_VoicePool* pool, int voice,
                                       float factor, int valid)
{
    PL_Voice* vo;
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return;
    vo = &pool->voices[voice];
    if (!valid || !isfinite(factor) || factor <= 0.0f) {
        vo->factorOverride = 1.0f;
        vo->factorOverrideValid = 0;
        return;
    }
    vo->factorOverride = factor;
    vo->factorOverrideValid = 1;
}

int pl_voice_pool_get_factor_override_valid(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0;
    return pool->voices[voice].factorOverrideValid;
}

float pl_voice_pool_get_factor_override(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 1.0f;
    return pool->voices[voice].factorOverride;
}

void pl_voice_pool_set_voice_factor(PL_VoicePool* pool, int voice, float factor)
{
    int maxV;
    if (pool == NULL)
        return;
    maxV = pl_vp_effective_max(pool);
    if (voice < 0 || voice >= maxV)
        return;
    {
        PL_Voice* vo = &pool->voices[voice];
        if (vo->state == PL_VOICE_STEALING)
            vo->pendingFactor = factor;
        else if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING
                 || vo->state == PL_VOICE_PRIMING) {
            vo->factor = factor;
            vo->appliedFactor = factor;   /* Paket I.4: Telemetrie */
        }
    }
}

void pl_voice_pool_snap_voice_factor(PL_VoicePool* pool, int voice, float factor)
{
    PL_Voice* vo;
    int maxV;
    if (pool == NULL)
        return;
    maxV = pl_vp_effective_max(pool);
    if (voice < 0 || voice >= maxV)
        return;
    vo = &pool->voices[voice];
    if (vo->state == PL_VOICE_STEALING) {
        vo->pendingFactor = factor;
        return;
    }
    if (vo->state != PL_VOICE_ACTIVE && vo->state != PL_VOICE_RELEASING
        && vo->state != PL_VOICE_PRIMING)
        return;
    vo->factor = factor;
    vo->startFactor = factor;   /* WP-92: Snap = Start gleich Ziel */
    vo->glideCurFactor = factor;
    /* Sofortiger Faktor-Snap in der Engine (kein Glide). Nur die
       Amplituden-Warmup-Blende bleibt aktiv -> klickfrei. */
    pl_vp_reset_all_factors(vo, factor);
    /* voice_reset_all_factors setzt bereits appliedFactor = factor. */
}

/* WP-92 (Follow-up): Nur den DSP-Faktor setzen. `vo->factor` (Noten-Ziel) und
 * `glideCurMidi` bleiben unangetastet; die Poly-Engine verwendet das pro Frame,
 * um ihren bereits geglaetteten Basis-Faktor ohne Motor-Nachglaettung
 * durchzureichen. Kein Alloc, kein Lock. */
void pl_voice_pool_snap_dsp_factor(PL_VoicePool* pool, int voice, float factor)
{
    PL_Voice* vo;
    int maxV;
    if (pool == NULL || !isfinite(factor) || factor <= 0.0f)
        return;
    maxV = pl_vp_effective_max(pool);
    if (voice < 0 || voice >= maxV)
        return;
    vo = &pool->voices[voice];
    if (vo->state == PL_VOICE_IDLE || vo->state == PL_VOICE_STEALING)
        return;
    pl_vp_reset_all_factors(vo, factor);
}

void pl_voice_pool_snap_voice_period(PL_VoicePool* pool, int voice,
                                     float periodSamples)
{
    PL_Voice* vo;
    int maxV;
    if (pool == NULL || !isfinite(periodSamples) || periodSamples <= 0.0f)
        return;
    maxV = pl_vp_effective_max(pool);
    if (voice < 0 || voice >= maxV)
        return;
    vo = &pool->voices[voice];
    if (vo->psola != NULL)
        pl_psola_voice_snap_period(vo->psola, periodSamples);
    if (vo->psolaLpc != NULL)
        pl_psola_voice_snap_period(vo->psolaLpc, periodSamples);
}

/* ------------------------------------------------------------------------- */
/*                           Sample-Pfad                                     */
/* ------------------------------------------------------------------------- */

