/*
 * PitchLab - Voice-Pool: unison allocation, victim selection & reconciler
 * (WP-121 Stage 3 split from monolithic pl_voice_pool.c).
 */

#include "pl_voice_pool_internal.h"

static int pool_count_voices_for_note(const PL_VoicePool* pool, int maxV, int note, int channel,
                                      int32_t noteId)
{
    int v, n = 0;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) &&
            pl_vp_voice_matches_id(vo, note, channel, noteId))
            ++n;
        else if (vo->state == PL_VOICE_STEALING &&
                 pl_vp_voice_pending_matches_id(vo, note, channel, noteId))
            ++n;
    }
    return n;
}

/* Kleinster freier Rang >= 1 innerhalb einer Note (deterministische,
 * lueckenlose Pan-Verteilung). Reine Stack-Arbeit, keine Allokation. */
static int pool_find_unused_rank(const PL_VoicePool* pool, int maxV, int note, int channel,
                                 int32_t noteId)
{
    int used[PL_MAX_VOICES];
    int v, r;
    memset(used, 0, sizeof(used));
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        int rank = -1;
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) &&
            pl_vp_voice_matches_id(vo, note, channel, noteId))
            rank = vo->unisonRank;
        else if (vo->state == PL_VOICE_STEALING &&
                 pl_vp_voice_pending_matches_id(vo, note, channel, noteId))
            rank = vo->pendingUnisonRank;
        if (rank > 0 && rank < PL_MAX_VOICES)
            used[rank] = 1;
    }
    for (r = 1; r < PL_MAX_VOICES; ++r)
        if (!used[r])
            return r;
    return PL_MAX_VOICES - 1;
}

/* Vergleichsregeln der Steal-Auswahl (kleiner Gain = leiser). */
static int pool_cmp_quiet_rank_old(const PL_Voice* a, const PL_Voice* b)
{
    if (a->gain < b->gain - 1e-6f) return 1;
    if (a->gain > b->gain + 1e-6f) return 0;
    if (a->unisonRank > b->unisonRank) return 1;
    if (a->unisonRank < b->unisonRank) return 0;
    return a->startOrder < b->startOrder;
}

static int pool_cmp_rank_quiet_old(const PL_Voice* a, const PL_Voice* b)
{
    if (a->unisonRank > b->unisonRank) return 1;
    if (a->unisonRank < b->unisonRank) return 0;
    if (a->gain < b->gain - 1e-6f) return 1;
    if (a->gain > b->gain + 1e-6f) return 0;
    return a->startOrder < b->startOrder;
}

static int pool_cmp_quiet_old(const PL_Voice* a, const PL_Voice* b)
{
    if (a->gain < b->gain - 1e-6f) return 1;
    if (a->gain > b->gain + 1e-6f) return 0;
    return a->startOrder < b->startOrder;
}

/* Primaerstimme (isClone == 0) auswaehlen. Clone-First: eine echte Taste
 * verdraengt zuerst eine Kopie und nie eine gehaltene Primaerstimme, solange
 * irgendeine Kopie/ausklingende Stimme frei wird. */
static int pool_pick_victim_primary(const PL_VoicePool* pool, int maxV)
{
    int v, best;

    /* Tier 0: erste freie Stimme. */
    for (v = 0; v < maxV; ++v)
        if (pool->voices[v].state == PL_VOICE_IDLE)
            return v;

    /* Tier 1: ausklingende Kopie (leiseste, hoechster Rang, aelteste). */
    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_RELEASING || !vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_rank_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    /* Tier 2: Steal, der nur eine Kopie oder Idle werden sollte. */
    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_STEALING)
            continue;
        if (vo->pendingNote >= 0 && !vo->pendingIsClone)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    /* Tier 3: klingende Kopie - bevorzugt von der Note mit den meisten
     * Stimmen, damit Diebstahl ueber die Akkordtoene balanciert bleibt. */
    best = -1;
    {
        int bestCount = -1;
        for (v = 0; v < maxV; ++v) {
            const PL_Voice* vo = &pool->voices[v];
            int cnt;
            if ((vo->state != PL_VOICE_ACTIVE
                 && vo->state != PL_VOICE_PRIMING) || !vo->isClone)
                continue;
            cnt =
                pool_count_voices_for_note(pool, maxV, vo->note, vo->voiceChannel, vo->voiceNoteId);
            if (best < 0 || cnt > bestCount
                || (cnt == bestCount
                    && pool_cmp_rank_quiet_old(vo, &pool->voices[best]))) {
                best = v;
                bestCount = cnt;
            }
        }
    }
    if (best >= 0)
        return best;

    /* Tier 4: ausklingende Primaerstimme. */
    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_RELEASING || vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    /* Tier 5: letzter Ausweg (nHeld > maxV): leiseste Primaerstimme. */
    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state == PL_VOICE_IDLE || vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    return best;
}

/* Kopie (isClone == 1) auswaehlen. Eine Kopie stiehlt NIE eine klingende
 * Primaerstimme. */
static int pool_pick_victim_clone(const PL_VoicePool* pool, int maxV,
                                  int allowRebalanceSteal,
                                  int targetPerNoteForOwner)
{
    int v, best;

    for (v = 0; v < maxV; ++v)
        if (pool->voices[v].state == PL_VOICE_IDLE)
            return v;

    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_RELEASING || !vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_rank_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_RELEASING || vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_STEALING || vo->pendingNote >= 0)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    /* Tier 4: nur der Reconciler darf eine ueberzaehlige Kopie umverteilen. */
    if (allowRebalanceSteal) {
        int bestExcess = 0;
        best = -1;
        for (v = 0; v < maxV; ++v) {
            const PL_Voice* vo = &pool->voices[v];
            int cnt, excess;
            if ((vo->state != PL_VOICE_ACTIVE
                 && vo->state != PL_VOICE_PRIMING) || !vo->isClone)
                continue;
            cnt =
                pool_count_voices_for_note(pool, maxV, vo->note, vo->voiceChannel, vo->voiceNoteId);
            excess = cnt - targetPerNoteForOwner;
            if (excess <= 0)
                continue;
            if (best < 0 || excess > bestExcess
                || (excess == bestExcess
                    && pool_cmp_rank_quiet_old(vo, &pool->voices[best]))) {
                best = v;
                bestExcess = excess;
            }
        }
    }
    return best;
}

/* Slot zuweisen: freie Stimme exakt wie note_on_vel initialisieren, sonst
 * 20-ms-Steal einleiten. `pool_recent_record` nur fuer Primaerstimmen. */
static int pool_assign_slot(PL_VoicePool* pool, int slot, int note, int vel, float factor,
                            float startFactor, float startMidi, int isClone, int unisonRank,
                            float polyAt, int channel, int32_t noteId, float initTune)
{
    PL_Voice* vo;
    if (pool == NULL || slot < 0 || slot >= PL_MAX_VOICES)
        return -1;
    vo = &pool->voices[slot];
    if (!isfinite(initTune)) initTune = 0.0f;
    if (initTune < -96.0f) initTune = -96.0f;
    if (initTune > 96.0f) initTune = 96.0f;

    if (vo->state == PL_VOICE_IDLE) {
        vo->note = note;
        vo->pendingNote = -1;
        vo->factor = factor;
        vo->pendingFactor = factor;
        vo->startFactor = startFactor;
        vo->pendingStartFactor = startFactor;
        vo->glideCurMidi = startMidi;
        vo->glideCurFactor = startFactor;
        vo->pendingGlideCurMidi = startMidi;
        vo->velocity = vel;
        vo->pendingVelocity = vel;
        vo->polyAftertouch = polyAt;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = pl_vp_compute_vel_gain(
            vel, PL_ATOMIC_LOAD_RLX(&pool->velocityDepth));
        vo->activeAgeMs = 0.0f;                /* WP-100c: frisch geboren */
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        vo->gain = 0.0f;
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        vo->envStage = PL_ENV_ATTACK;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->envRelStart = 0.0f;
        vo->envRelStep = 0.0f;
        vo->startOrder = ++pool->orderCounter;
        vo->isClone = isClone;
        vo->pendingIsClone = 0;
        vo->unisonRank = unisonRank;
        vo->pendingUnisonRank = 0;
        vo->voiceChannel = channel;
        vo->voiceNoteId = noteId;
        vo->exprTuneTarget = initTune;
        vo->exprTuneCur = initTune;
        vo->pendingVoiceChannel = 0;
        vo->pendingVoiceNoteId = 0;
        vo->pendingExprTune = initTune;
        if (vo->ranSinceReset) {
            pl_vp_reset_dsp_state(pool, vo, startFactor);
        } else {
            memset(vo->apX1, 0, sizeof(vo->apX1));
            memset(vo->apY1, 0, sizeof(vo->apY1));
            pl_vp_reset_all_factors(vo, startFactor);
            /* WP-101b: frischer Slot -> Eingangsblende scharf schalten. */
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
        return slot;
    }

    /* Nicht frei: die verdraengte Primaerstimme bleibt als Glide-Quelle
     * erhalten, Kopien tragen nichts in recent[] ein. */
    if (!vo->isClone && vo->note >= 0)
        pl_vp_recent_record(pool, vo->note,
                           (vo->glideCurMidi >= 0.0f)
                               ? vo->glideCurMidi : (float)vo->note,
                           pl_vp_voice_current_factor(pool, slot));
    vo->pendingNote = note;
    vo->pendingFactor = factor;
    vo->pendingStartFactor = startFactor;
    vo->pendingGlideCurMidi = startMidi;
    vo->pendingVelocity = vel;
    vo->pendingIsClone = isClone;
    vo->pendingUnisonRank = unisonRank;
    vo->pendingIsHeldVoice = 0;
    vo->pendingVoiceChannel = channel;
    vo->pendingVoiceNoteId = noteId;
    vo->pendingExprTune = initTune;
    vo->state = PL_VOICE_STEALING;
    vo->startOrder = ++pool->orderCounter;
    return slot;
}

void pl_voice_pool_set_unison_mode(PL_VoicePool* pool, int mode)
{
    if (pool == NULL)
        return;
    if (mode < PL_UNISON_OFF) mode = PL_UNISON_OFF;
    if (mode > PL_UNISON_MAX) mode = PL_UNISON_MAX;
    PL_ATOMIC_STORE_RLX(&pool->unisonMode, mode);
}

int pl_voice_pool_get_unison_mode(const PL_VoicePool* pool)
{
    return (pool != NULL) ? PL_ATOMIC_LOAD_RLX(&pool->unisonMode)
                          : PL_UNISON_OFF;
}

int pl_voice_pool_note_on_unison(PL_VoicePool* pool, int note, int velocity,
                                 float factor, int monoMode,
                                 uint16_t* triggeredMaskOut)
{
    return pl_voice_pool_note_on_unison_expr(pool, note, velocity, factor, monoMode, 0, 0, 0.0f,
                                             triggeredMaskOut);
}

int pl_voice_pool_note_on_expr(PL_VoicePool* pool, int note, int velocity, float factor,
                               int channel, int32_t noteId, float initTuneSemis)
{
    return pl_voice_pool_note_on_unison_expr(pool, note, velocity, factor, 0, channel, noteId,
                                             initTuneSemis, NULL);
}

int pl_voice_pool_note_on_unison_expr(PL_VoicePool* pool, int note, int velocity, float factor,
                                      int monoMode, int channel, int32_t noteId,
                                      float initTuneSemis, uint16_t* triggeredMaskOut)
{
    int mode, maxV, vel, v, primaryV;
    int targetK;
    float startFactor, startMidi = -1.0f;
    uint16_t mask = 0u;
    float initTune = initTuneSemis;

    if (pool == NULL)
        return -1;
    if (!isfinite(initTune)) initTune = 0.0f;
    if (initTune < -96.0f) initTune = -96.0f;
    if (initTune > 96.0f) initTune = 96.0f;
    mode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode);

    /* Exakter Bypass: Off (1x) ist bit-identisch zum Bestand. */
    if (mode == PL_UNISON_OFF) {
        int reused = 0;
        v = pl_vp_note_on_vel_id_ex(pool, note, velocity, factor, channel, noteId, initTune,
                                    &reused);
        if (triggeredMaskOut != NULL)
            *triggeredMaskOut = (!reused && v >= 0) ? (uint16_t)(1u << v) : 0u;
        return v;
    }

    maxV = pl_vp_effective_max(pool);
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);

    if (pool->portamentoMode >= 0)
        pl_vp_recent_new_cluster(pool);

    /* Doppelte Note-On derselben Taste/Identitaet verdoppelt die Stimmen nicht. */
    primaryV = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) && !vo->isClone &&
            pl_vp_voice_matches_id(vo, note, channel, noteId)) {
            primaryV = v;
            break;
        }
        if (vo->state == PL_VOICE_STEALING && !vo->pendingIsClone &&
            pl_vp_voice_pending_matches_id(vo, note, channel, noteId)) {
            primaryV = v;
            break;
        }
    }
    if (primaryV >= 0) {
        for (v = 0; v < maxV; ++v) {
            PL_Voice* vo = &pool->voices[v];
            if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) &&
                pl_vp_voice_matches_id(vo, note, channel, noteId)) {
                vo->factor = factor;
                vo->velocity = vel;
                vo->polyAftertouch = 0.0f;
                vo->voiceChannel = channel;
                vo->voiceNoteId = noteId;
                vo->exprTuneTarget = initTune;
                if (vo->gain <= 0.0f) vo->exprTuneCur = initTune;
            } else if (vo->state == PL_VOICE_STEALING &&
                       pl_vp_voice_pending_matches_id(vo, note, channel, noteId)) {
                vo->pendingFactor = factor;
                vo->pendingVelocity = vel;
                vo->pendingVoiceChannel = channel;
                vo->pendingVoiceNoteId = noteId;
                vo->pendingExprTune = initTune;
            }
        }
        if (triggeredMaskOut != NULL) *triggeredMaskOut = 0u;
        return primaryV;
    }

    /* WP-119: Primaerstimme (plus Kopien) nahtlos aus PL_VOICE_RELEASING
     * zurueckholen, solange das Note-Off im kurzen Fenster liegt. */
    {
        const int maxRelSamp = pl_vp_reattach_max_samples(pool);
        const int legacy = (channel == 0 && noteId == 0) ? 1 : 0;
        int reattachPrimary = -1;
        for (v = 0; v < maxV; ++v) {
            const PL_Voice* vo = &pool->voices[v];
            int match;
            if (vo->isClone) continue;
            if (legacy) {
                match = pl_vp_can_reattach_same_note(pool, vo, note, maxRelSamp);
            } else {
                match = (vo->state == PL_VOICE_RELEASING && vo->note == note &&
                         pl_vp_voice_matches_id(vo, note, channel, noteId) &&
                         vo->releaseSamples <= maxRelSamp && vo->gain > 1.0e-4f)
                            ? 1
                            : 0;
            }
            if (!match) continue;
            if (reattachPrimary < 0 || vo->gain > pool->voices[reattachPrimary].gain + 1.0e-6f ||
                (fabsf(vo->gain - pool->voices[reattachPrimary].gain) <= 1.0e-6f &&
                 vo->releaseSamples < pool->voices[reattachPrimary].releaseSamples)) {
                reattachPrimary = v;
            }
        }
        if (reattachPrimary >= 0) {
            PL_Voice* pvo = &pool->voices[reattachPrimary];
            pl_vp_reattach_releasing(pool, pvo, vel, factor);
            if (!legacy) {
                pvo->voiceChannel = channel;
                pvo->voiceNoteId = noteId;
                pvo->exprTuneTarget = initTune;
                pvo->exprTuneCur = initTune;
            }
            for (v = 0; v < maxV; ++v) {
                PL_Voice* vo = &pool->voices[v];
                int match;
                if (v == reattachPrimary || !vo->isClone) continue;
                if (legacy)
                    match = pl_vp_can_reattach_same_note(pool, vo, note, maxRelSamp);
                else
                    match = (vo->state == PL_VOICE_RELEASING && vo->note == note &&
                             pl_vp_voice_matches_id(vo, note, channel, noteId) &&
                             vo->releaseSamples <= maxRelSamp && vo->gain > 1.0e-4f)
                                ? 1
                                : 0;
                if (match) {
                    pl_vp_reattach_releasing(pool, vo, vel, factor);
                    if (!legacy) {
                        vo->voiceChannel = channel;
                        vo->voiceNoteId = noteId;
                        vo->exprTuneTarget = initTune;
                        vo->exprTuneCur = initTune;
                    }
                }
            }
            pl_vp_recent_invalidate_note(pool, note);
            if (monoMode == 0) {
                pool->unisonFillTimerMs = 0.0f;
                pool->unisonFillPending = 1;
            }
            if (triggeredMaskOut != NULL) *triggeredMaskOut = 0u;
            return reattachPrimary;
        }
    }

    /* Portamento-Start EINMAL pro MIDI-Note berechnen. */
    startFactor = pl_vp_find_portamento_start_factor(pool, note, factor,
                                                    &startMidi);

    primaryV = pool_pick_victim_primary(pool, maxV);
    if (primaryV < 0)
        return -1;
    pool_assign_slot(pool, primaryV, note, vel, factor, startFactor, startMidi, 0, 0, 0.0f, channel,
                     noteId, initTune);
    mask |= (uint16_t)(1u << primaryV);

    if (monoMode != 0) {
        targetK = (mode == PL_UNISON_FILL) ? maxV
                                           : PL_VP_MIN(mode + 1, maxV);
        for (v = 1; v < targetK; ++v) {
            int slot = pool_pick_victim_clone(pool, maxV, 0, 0);
            int rank;
            if (slot < 0)
                break;
            rank = pool_find_unused_rank(pool, maxV, note, channel, noteId);
            pool_assign_slot(pool, slot, note, vel, factor, startFactor, startMidi, 1, rank, 0.0f,
                             channel, noteId, initTune);
            mask |= (uint16_t)(1u << slot);
        }
    } else if (mode != PL_UNISON_FILL) {
        targetK = PL_VP_MIN(mode + 1, maxV);
        for (v = 1; v < targetK; ++v) {
            int slot = pool_pick_victim_clone(pool, maxV, 0, 0);
            int rank;
            if (slot < 0)
                break;
            rank = pool_find_unused_rank(pool, maxV, note, channel, noteId);
            pool_assign_slot(pool, slot, note, vel, factor, startFactor, startMidi, 1, rank, 0.0f,
                             channel, noteId, initTune);
            mask |= (uint16_t)(1u << slot);
        }
    }
    /* Fill in MIDI Poly: erst nach der Entprellung auffuellen. Auch der
     * Top-up eines 2x/3x/4x-Akkords nach einer Ueberlappung laeuft so. */
    if (monoMode == 0) {
        pool->unisonFillTimerMs = 0.0f;
        pool->unisonFillPending = 1;
    }

    if (triggeredMaskOut != NULL)
        *triggeredMaskOut = mask;
    return primaryV;
}

int pl_voice_pool_takeover_unison_vel(PL_VoicePool* pool, int note,
                                      int velocity, float factor,
                                      uint16_t* triggeredMaskOut)
{
    int mode, maxV, vel, v, targetK, nNon = 0, kept, primaryV = -1;
    int order[PL_MAX_VOICES];
    uint16_t mask = 0u;

    if (pool == NULL || note < 0 || note > 127)
        return -1;
    mode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode);

    if (mode == PL_UNISON_OFF) {
        v = pl_voice_pool_takeover_note_vel(pool, note, velocity, factor);
        if (triggeredMaskOut != NULL)
            *triggeredMaskOut = 0u;
        return v;
    }

    maxV = pl_vp_effective_max(pool);
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);
    targetK = (mode == PL_UNISON_FILL) ? maxV : PL_VP_MIN(mode + 1, maxV);

    for (v = 0; v < maxV; ++v) {
        if (pool->voices[v].state != PL_VOICE_IDLE)
            ++nNon;
    }
    if (nNon == 0)
        return -1;   /* Erster Ton aus der Stille: note_on_unison (Kaltstart) */

    /* Nur EINE Recent-Quelle je MIDI-Note eintragen (erste klingende Stimme). */
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state == PL_VOICE_IDLE)
            continue;
        if (vo->note >= 0)
            pl_vp_recent_record(pool, vo->note,
                               (vo->glideCurMidi >= 0.0f)
                                   ? vo->glideCurMidi : (float)vo->note,
                               pl_vp_voice_current_factor(pool, v));
        break;
    }

    /* Uebernahme-Reihenfolge: Primaerstimme zuerst, dann nach Rang. */
    {
        int n = 0;
        for (v = 0; v < maxV; ++v) {
            if (pool->voices[v].state == PL_VOICE_IDLE)
                continue;
            order[n++] = v;
        }
        for (v = 1; v < n; ++v) {
            const int idx = order[v];
            const PL_Voice* vi = &pool->voices[idx];
            int j = v - 1;
            while (j >= 0) {
                const PL_Voice* vj = &pool->voices[order[j]];
                int before = (vi->isClone < vj->isClone)
                    || (vi->isClone == vj->isClone
                        && (vi->unisonRank < vj->unisonRank
                            || (vi->unisonRank == vj->unisonRank
                                && idx < order[j])));
                if (before)
                    break;
                order[j + 1] = order[j];
                --j;
            }
            order[j + 1] = idx;
        }
    }

    kept = (targetK < nNon) ? targetK : nNon;
    for (v = 0; v < kept; ++v) {
        int idx = order[v];
        PL_Voice* vo = &pool->voices[idx];
        int   oldNote = vo->note;
        float oldMidi = (vo->glideCurMidi >= 0.0f)
                            ? vo->glideCurMidi : (float)oldNote;
        /* WP-100c: Portamento nur bei echter Ueberlappung; aus einer gerade
         * losgelassenen Stimme nur innerhalb des gewaehlten ms-Fensters. */
        const int wasReleasing = (vo->state == PL_VOICE_RELEASING);
        const float oldReleaseAgeMs = vo->releaseAgeMs;
        int allowPortamento;

        if (pool->portamentoMode < 0)
            allowPortamento = 0;
        else if (pool->portamentoMode >= PL_PORTAMENTO_ALWAYS)
            allowPortamento = 1;
        else if (wasReleasing)
            allowPortamento = (pool->portamentoMode > 0
                && oldReleaseAgeMs <= (float)pool->portamentoMode) ? 1 : 0;
        else
            allowPortamento = 1;

        if (vo->state == PL_VOICE_RELEASING
            || vo->state == PL_VOICE_STEALING) {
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

        vo->note = note;
        vo->pendingNote = -1;
        vo->factor = factor;
        vo->pendingFactor = factor;
        vo->velocity = vel;
        vo->pendingVelocity = vel;
        vo->polyAftertouch = 0.0f;
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        /* WP-100: Primaerstimme bleibt Rang 0, alle weiteren werden Kopien. */
        vo->isClone = (v == 0) ? 0 : 1;
        vo->unisonRank = v;
        vo->pendingIsClone = 0;
        vo->pendingUnisonRank = 0;
        pl_vp_clear_voice_identity(vo);

        if (pool->glideMs <= 0.0f) {
            pl_vp_reset_all_factors(vo, factor);
            vo->startFactor = factor;
            vo->glideCurMidi = -1.0f;
            vo->glideCurFactor = factor;
        } else {
            vo->startFactor = pl_vp_voice_current_factor(pool, idx);
            if (allowPortamento && oldNote >= 0) {
                vo->glideCurMidi = oldMidi;
                vo->glideCurFactor = vo->startFactor;
            } else {
                vo->glideCurMidi = -1.0f;
                vo->glideCurFactor = factor;
            }
        }
        if (v == 0)
            primaryV = idx;
    }

    /* Ueberzaehlige Stimmen (z.B. Poly-Akkord -> Mono oder 4x -> 2x) sauber
     * ausblenden. */
    for (v = kept; v < nNon; ++v) {
        PL_Voice* vo = &pool->voices[order[v]];
        vo->pendingNote = -1;
        vo->polyAftertouch = 0.0f;
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        pl_vp_begin_release(pool, vo);
        vo->state = PL_VOICE_RELEASING;
    }

    /* Zu wenige Stimmen: mit dem Glide-Zustand der Primaerstimme auffuellen. */
    if (kept < targetK && kept > 0) {
        const PL_Voice* pv = &pool->voices[primaryV];
        for (v = kept; v < targetK; ++v) {
            int slot = pool_pick_victim_clone(pool, maxV, 0, 0);
            int rank;
            if (slot < 0)
                break;
            rank = pool_find_unused_rank(pool, maxV, note, 0, 0);
            pool_assign_slot(pool, slot, note, vel, factor, pv->startFactor, pv->glideCurMidi, 1,
                             rank, 0.0f, 0, 0, 0.0f);
            mask |= (uint16_t)(1u << slot);
        }
    }

    if (kept <= 0)
        return -1;
    if (triggeredMaskOut != NULL)
        *triggeredMaskOut = mask;
    return primaryV;
}

uint16_t pl_voice_pool_reconcile_unison(PL_VoicePool* pool, float dtMs,
                                        int monoMode, int forceNow)
{
    typedef struct {
        int note;
        int channel;
        int32_t noteId;
        int primaryIdx;
        int count;
        int target;
        int vel;
        float factor;
        float curFactor;
        float curMidi;
        float polyAt;
        float exprTune;
    } HeldUni;
    HeldUni held[PL_MAX_VOICES];
    int nHeld = 0;
    int mode, maxV, i, v, paramChanged;
    uint16_t mask = 0u;

    (void)monoMode;
    if (pool == NULL)
        return 0u;
    mode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode);
    maxV = pl_vp_effective_max(pool);

    paramChanged = (mode != pool->lastReconcileMode)
                || (maxV != pool->lastReconcileMaxV);
    if (paramChanged) {
        pool->lastReconcileMode = mode;
        pool->lastReconcileMaxV = maxV;
        pool->unisonFillPending = 1;
        pool->unisonFillTimerMs = PL_UNISON_FILL_DEBOUNCE_MS;
    }
    if (!pool->unisonFillPending && !forceNow)
        return 0u;

    if (!isfinite(dtMs) || !(dtMs > 0.0f))
        dtMs = 0.0f;
    pool->unisonFillTimerMs += dtMs;
    if (!forceNow && !paramChanged
        && pool->unisonFillTimerMs < PL_UNISON_FILL_DEBOUNCE_MS)
        return 0u;

    /* Case A: Off (1x). Kopien klickfrei ausblenden. */
    if (mode == PL_UNISON_OFF) {
        for (v = 0; v < maxV; ++v) {
            PL_Voice* vo = &pool->voices[v];
            if (vo->isClone
                && (vo->state == PL_VOICE_ACTIVE
                    || vo->state == PL_VOICE_PRIMING)) {
                vo->releaseAgeMs = 0.0f;
                vo->releaseSamples = 0;
                pl_vp_begin_release(pool, vo);
                vo->state = PL_VOICE_RELEASING;
                vo->polyAftertouch = 0.0f;
            }
            if (vo->state == PL_VOICE_STEALING && vo->pendingIsClone) {
                vo->pendingNote = -1;
                vo->pendingIsClone = 0;
                vo->pendingUnisonRank = 0;
            }
        }
        pool->unisonFillPending = 0;
        return 0u;
    }

    /* Case B: 2x/3x/4x/Fill. Gehaltene Primaer-Noten einsammeln. */
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        int note = -1;
        int channel = 0;
        int32_t noteId = 0;
        float factor = 1.0f, curFactor = 1.0f, curMidi = -1.0f, polyAt = 0.0f;
        float exprTune = 0.0f;
        int vel = 127;
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
            && !vo->isClone) {
            note = vo->note;
            channel = vo->voiceChannel;
            noteId = vo->voiceNoteId;
            vel = vo->velocity;
            factor = vo->factor;
            curMidi = vo->glideCurMidi;
            curFactor = (curMidi >= 0.0f)
                            ? pl_vp_voice_current_factor(pool, v) : vo->factor;
            polyAt = vo->polyAftertouch;
            exprTune = vo->exprTuneTarget;
        } else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0
                   && !vo->pendingIsClone) {
            note = vo->pendingNote;
            channel = vo->pendingVoiceChannel;
            noteId = vo->pendingVoiceNoteId;
            vel = vo->pendingVelocity;
            factor = vo->pendingFactor;
            curMidi = vo->pendingGlideCurMidi;
            curFactor = vo->pendingStartFactor;
            polyAt = 0.0f;
            exprTune = vo->pendingExprTune;
        }
        if (note < 0)
            continue;
        {
            int dup = 0;
            for (i = 0; i < nHeld; ++i)
                if (held[i].note == note && held[i].channel == channel && held[i].noteId == noteId)
                    dup = 1;
            if (dup)
                continue;
        }
        if (nHeld >= PL_MAX_VOICES)
            break;
        held[nHeld].note = note;
        held[nHeld].channel = channel;
        held[nHeld].noteId = noteId;
        held[nHeld].primaryIdx = v;
        held[nHeld].count = 0;
        held[nHeld].target = 1;
        held[nHeld].vel = vel;
        held[nHeld].factor = factor;
        held[nHeld].curFactor = curFactor;
        held[nHeld].curMidi = curMidi;
        held[nHeld].polyAt = polyAt;
        held[nHeld].exprTune = exprTune;
        ++nHeld;
    }

    /* Aufsteigend nach Notennummer (deterministische Restverteilung). */
    for (v = 1; v < nHeld; ++v) {
        HeldUni tmp = held[v];
        int j = v - 1;
        while (j >= 0 && held[j].note > tmp.note) {
            held[j + 1] = held[j];
            --j;
        }
        held[j + 1] = tmp;
    }

    if (nHeld == 0) {
        pool->unisonFillPending = 0;
        return 0u;
    }
    for (i = 0; i < nHeld; ++i)
        held[i].count =
            pool_count_voices_for_note(pool, maxV, held[i].note, held[i].channel, held[i].noteId);

    /* Zielzahlen. */
    if (mode == PL_UNISON_FILL) {
        const int base = maxV / nHeld;
        const int rem = maxV % nHeld;
        for (i = 0; i < nHeld; ++i)
            held[i].target = base + ((i < rem) ? 1 : 0);
    } else {
        const int K = mode + 1;
        int budget = maxV - nHeld;
        int any = 1;
        for (i = 0; i < nHeld; ++i)
            held[i].target = 1;
        while (budget > 0 && any) {
            any = 0;
            for (i = 0; i < nHeld && budget > 0; ++i) {
                if (held[i].target < K) {
                    ++held[i].target;
                    --budget;
                    any = 1;
                }
            }
        }
    }

    /* Ueberzaehlige Kopien abbauen (live 4x -> 2x / Fill -> 2x). */
    for (i = 0; i < nHeld; ++i) {
        while (held[i].count > held[i].target) {
            int best = -1, bestRank = -1, bestSteal = 0;
            for (v = 0; v < maxV; ++v) {
                PL_Voice* vo = &pool->voices[v];
                int isSteal = 0, rank = -1;
                if (vo->state == PL_VOICE_STEALING && vo->pendingIsClone &&
                    pl_vp_voice_pending_matches_id(vo, held[i].note, held[i].channel,
                                                   held[i].noteId)) {
                    isSteal = 1;
                    rank = vo->pendingUnisonRank;
                } else if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) &&
                           vo->isClone &&
                           pl_vp_voice_matches_id(vo, held[i].note, held[i].channel,
                                                  held[i].noteId)) {
                    rank = vo->unisonRank;
                } else {
                    continue;
                }
                if (best < 0 || rank > bestRank
                    || (rank == bestRank && isSteal && !bestSteal)) {
                    best = v;
                    bestRank = rank;
                    bestSteal = isSteal;
                }
            }
            if (best < 0)
                break;
            if (pool->voices[best].state == PL_VOICE_STEALING) {
                pool->voices[best].pendingNote = -1;
                pool->voices[best].pendingIsClone = 0;
                pool->voices[best].pendingUnisonRank = 0;
            } else {
                pool->voices[best].releaseAgeMs = 0.0f;
                pool->voices[best].releaseSamples = 0;
                pl_vp_begin_release(pool, &pool->voices[best]);
                pool->voices[best].state = PL_VOICE_RELEASING;
                pool->voices[best].polyAftertouch = 0.0f;
            }
            --held[i].count;
        }
    }

    /* Unterbelegte Noten auffuellen, round-robin. */
    {
        int any = 1;
        while (any) {
            any = 0;
            for (i = 0; i < nHeld; ++i) {
                int slot, rank, owner = -1;
                if (held[i].count >= held[i].target)
                    continue;
                slot = pool_pick_victim_clone(pool, maxV, 0, 0);
                if (slot < 0) {
                    /* Ausgleich: die Kopie der Note mit dem groessten
                     * Ueberschuss umhaengen (nur Fill braucht das aktiv;
                     * 2x..4x nutzt es nur, wenn eine Note zu viel hat). */
                    int bestExcess = 0, bestV = -1, bestRank = -1;
                    int j;
                    for (j = 0; j < nHeld; ++j) {
                        int excess = held[j].count - held[j].target;
                        if (excess <= 0)
                            continue;
                        for (v = 0; v < maxV; ++v) {
                            PL_Voice* vo = &pool->voices[v];
                            if ((vo->state != PL_VOICE_ACTIVE && vo->state != PL_VOICE_PRIMING) ||
                                !vo->isClone ||
                                !pl_vp_voice_matches_id(vo, held[j].note, held[j].channel,
                                                        held[j].noteId))
                                continue;
                            if (bestV < 0 || excess > bestExcess
                                || (excess == bestExcess
                                    && vo->unisonRank > bestRank)) {
                                bestExcess = excess;
                                bestV = v;
                                bestRank = vo->unisonRank;
                                owner = j;
                            }
                        }
                    }
                    if (bestV < 0) {
                        any = 0;
                        break;
                    }
                    slot = bestV;
                }
                any = 1;
                rank = pool_find_unused_rank(pool, maxV, held[i].note, held[i].channel,
                                             held[i].noteId);
                pool_assign_slot(pool, slot, held[i].note, held[i].vel, held[i].factor,
                                 held[i].curFactor, held[i].curMidi, 1, rank, held[i].polyAt,
                                 held[i].channel, held[i].noteId, held[i].exprTune);
                ++held[i].count;
                if (owner >= 0 && held[owner].count > 0)
                    --held[owner].count;
                mask |= (uint16_t)(1u << slot);
            }
        }
    }

    pool->unisonFillPending = 0;
    return mask;
}

/* Dauerhaft gehaltene Note (WP-46 Schritt 3): siehe Header. Der Audio-Thread
 * ruft diese Funktion einmal pro FREE-Block auf; sie ist damit idempotent:
 * klingt die Note bereits, wird nur der Ziel-Faktor nachgezogen. */
