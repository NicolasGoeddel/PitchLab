/*
 * PitchLab - PL_Instance: parameter application & reconfig request engine
 * (WP-121 Stage 4 split from monolithic pl_instance.c).
 */

#include "pl_instance_internal.h"

int pl_inst_mode_uses_poly_engine(int src)
{
    /* WP-46: Alle sieben Pitch-Modi laufen ueber den Poly-Motor. Der Wert
     * bleibt als benannte Funktion erhalten, damit die Aufrufstelle lesbar
     * bleibt; das Ergebnis ist seit WP-46 konstant 1. */
    (void)src;
    return 1;
}

/* WP-105: gemeinsames Leeren der Poly-Tasten-/Sustain-Spiegel. */

int pl_inst_req_pending(const PL_Instance* s, PL_RequestCat cat)
{
    const PL_RequestSlot* r = &s->req[cat];
    return atomic_load_explicit(&r->wishSeq, memory_order_acquire)
           != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed);
}

/* Wunsch setzen: atomar, allokationsfrei, ohne Lock. Mehrfache gleiche
 * Wuensche erzeugen KEINE neue Sequenz (kein Umbau-Churn, wenn der Audio-Pfad
 * pro Block dieselbe Kanalzahl meldet). */
void pl_inst_req_set(PL_Instance* s, PL_RequestCat cat, int a, int b)
{
    PL_RequestSlot* r = &s->req[cat];
    if (atomic_load_explicit(&r->a, memory_order_relaxed) == a
        && atomic_load_explicit(&r->b, memory_order_relaxed) == b)
        return;
    atomic_store_explicit(&r->a, a, memory_order_relaxed);
    atomic_store_explicit(&r->b, b, memory_order_relaxed);
    atomic_fetch_add_explicit(&r->wishSeq, 1u, memory_order_release);
}

int pl_inst_current_fft_size(PL_Instance* s)
{
    int idx = (int)(pl_inst_pget(s, PL_PARAM_FFT_SIZE) + 0.5f);
    idx = pl_inst_clamp(idx, 0, 3);
    return pl_params_fft_size_from_index(idx);
}

int pl_inst_current_osamp(PL_Instance* s)
{
    int idx = (int)(pl_inst_pget(s, PL_PARAM_OVERSAMPLING) + 0.5f);
    idx = pl_inst_clamp(idx, 0, 1);
    return pl_params_oversampling_from_index(idx);
}

/* Engine-Wunsch (FFT-/Oversampling-Parameterindex) aus dem Parameter-Spiegel. */
void pl_inst_request_engine_from_params(PL_Instance* s)
{
    pl_inst_req_set(s, PL_RQ_ENGINE,
            pl_inst_clamp((int)(pl_inst_pget(s, PL_PARAM_FFT_SIZE) + 0.5f), 0, 3),
            pl_inst_clamp((int)(pl_inst_pget(s, PL_PARAM_OVERSAMPLING) + 0.5f), 0, 1));
}

/* Latenz der AKTIVEN Konfiguration (WP-30.3, einzige Latenzquelle).
 * WP-46 Schritt 6: Es gibt nur noch den Poly-Motor; die gemeldete Latenz ist
 * ausschliesslich die der aktiven Swap-Engine. Ein nicht aufgebauter Pool
 * meldet 0 (definierter Zustand, kein Codec-Ersatzpfad). */

void pl_inst_sync_auto_target_from_params(PL_Instance* s)
{
    int src, det, prof;
    float minHz, targetMs;
    if (s->polySwap == NULL)
        return;
    src   = (int)(pl_inst_pget(s, PL_PARAM_PITCH_SOURCE) + 0.5f);
    det   = (int)(pl_inst_pget(s, PL_PARAM_PITCH_DETECTOR) + 0.5f);
    prof  = (int)(pl_inst_pget(s, PL_PARAM_DETECTION_PROFILE) + 0.5f);
    minHz = pl_inst_pget(s, PL_PARAM_PITCH_MIN_HZ);
    targetMs = pl_pitch_detect_nominal_sync_ms(det, prof, minHz);
    if (src == PL_SRC_REFERENCE) {
        int rDet   = (int)(pl_inst_pget(s, PL_PARAM_REF_PITCH_DETECTOR) + 0.5f);
        int rProf  = (int)(pl_inst_pget(s, PL_PARAM_REF_DETECTION_PROFILE) + 0.5f);
        float rMin = pl_inst_pget(s, PL_PARAM_REF_PITCH_MIN_HZ);
        float rMs  = pl_pitch_detect_nominal_sync_ms(rDet, rProf, rMin);
        if (rMs > targetMs)
            targetMs = rMs;
    }
    pl_poly_swap_set_detector_sync_auto_ms(s->polySwap, targetMs);
}

/* WP-96b: Nur Modi, die den Detektor wirklich brauchen, zahlen den Vorlauf.
 * Free sowie MIDI Mono/Poly mit Fixed Root laufen ohne Tonhoehenbezug und
 * bekommen exakt 0 ms Extra-Latenz. Sidechain/Scale/MIDI Chord/Target Note/
 * Relative haengen dagegen vom erkannten f0 ab. */
int pl_inst_sync_needed_for_mode(int src, int ref)
{
    if (src == PL_SRC_FREE || src == PL_SRC_FIXED_STACK)
        return 0;
    if ((src == PL_SRC_MIDI_MONO || src == PL_SRC_MIDI_POLY)
        && ref == PL_REF_FIXED_A4)
        return 0;
    return 1;
}

void pl_inst_sync_mode_activity_from_params(PL_Instance* s)
{
    int src, ref;
    if (s->polySwap == NULL)
        return;
    src = (int)(pl_inst_pget(s, PL_PARAM_PITCH_SOURCE) + 0.5f);
    ref = (int)(pl_inst_pget(s, PL_PARAM_PITCH_REFERENCE) + 0.5f);
    pl_poly_swap_set_sync_active_for_mode(
        s->polySwap, pl_inst_sync_needed_for_mode(src, ref));
}

/* WP-82/WP-99c: Die Humanize-Parameter bilden gemeinsam den Parameterblock
 * der Humanize-Instanz. Jede Aenderung liest den vollstaendigen Satz aus dem
 * atomaren Spiegel und spiegelt ihn ueber den Swap-Layer. Kein Lock. */
void pl_inst_apply_humanize_from_params(PL_Instance* s)
{
    PL_HumanizeParams hp;
    if (s->polySwap == NULL)
        return;
    hp.amount      = pl_inst_clampf(pl_inst_pget(s, PL_PARAM_HUMANIZE_AMOUNT), 0.0f, 100.0f)
                     * 0.01f;
    hp.timingMs    = pl_inst_clampf(pl_inst_pget(s, PL_PARAM_HUMANIZE_TIMING_MS),
                               0.0f, 30.0f);
    hp.detuneCents = pl_inst_clampf(pl_inst_pget(s, PL_PARAM_HUMANIZE_DETUNE_CENTS),
                               0.0f, 30.0f);
    hp.scoop       = pl_inst_clampf(pl_inst_pget(s, PL_PARAM_HUMANIZE_SCOOP), 0.0f, 100.0f)
                     * 0.01f;
    hp.dynamics    = pl_inst_clampf(pl_inst_pget(s, PL_PARAM_HUMANIZE_DYNAMICS),
                               0.0f, 100.0f) * 0.01f;
    hp.formantSpreadPct = pl_inst_clampf(pl_inst_pget(s, PL_PARAM_HUMANIZE_FORMANT_SPREAD),
                                    0.0f, 50.0f);
    hp.retriggerMs = pl_inst_clampf(pl_inst_pget(s, PL_PARAM_HUMANIZE_RETRIGGER_MS),
                               0.0f, 200.0f);
    hp.voiceCharacterPct = pl_inst_clampf(pl_inst_pget(s, PL_PARAM_VOICE_CHARACTER),
                                     0.0f, 100.0f);
    pl_poly_swap_set_humanize(s->polySwap, &hp);
}

/* WP-114: alle vier ADSR-Parameter gemeinsam an den Swap-Layer spiegeln. */
void pl_inst_apply_env_from_params(PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return;
    pl_poly_swap_set_env_adsr(
        s->polySwap,
        pl_inst_clampf(pl_inst_pget(s, PL_PARAM_ENV_ATTACK_MS), 0.0f, 2000.0f),
        pl_inst_clampf(pl_inst_pget(s, PL_PARAM_ENV_DECAY_MS), 0.0f, 2000.0f),
        pl_inst_clampf(pl_inst_pget(s, PL_PARAM_ENV_SUSTAIN_PCT), 0.0f, 100.0f),
        pl_inst_clampf(pl_inst_pget(s, PL_PARAM_ENV_RELEASE_MS), 20.0f, 4000.0f));
}

void pl_inst_apply_parameter(PL_Instance* s, PL_ParamId id, float value, int mode)
{
    const int live = (mode == PL_MODE_LIVE);

    switch (id) {
    case PL_PARAM_PITCH_SEMITONES:
        /* WP-46 Schritt 6: Der Halbton-Offset geht ausschliesslich an den
         * Poly-Motor; der frueher gespiegelte Codec-Zielwert ist entfallen. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_pitch_offset_semitones(s->polySwap, value);
        break;

    case PL_PARAM_FFT_SIZE:
    case PL_PARAM_OVERSAMPLING:
        /* WP-33: NUR Wunsch. Der Poly-Reconfigure wird ausschliesslich in
         * service() angewendet; der Panik-Wunsch bleibt hier, weil er kein
         * Umbau ist. */
        pl_inst_request_engine_from_params(s);
        if (live && s->midiOut != NULL)
            pl_midi_out_request_panic(s->midiOut);
        break;

    case PL_PARAM_A4:
        if (s->detector != NULL)    pl_pitch_detect_setA4(s->detector, value);
        if (s->refDetector != NULL) pl_pitch_detect_setA4(s->refDetector, value);
        if (s->midiOut != NULL)     pl_midi_out_setA4(s->midiOut, value);
        /* WP-32b: Resolver-a4 kommt blocklokal aus dem Snapshot. */
        if (s->polySwap != NULL)    pl_poly_swap_set_a4(s->polySwap, value);
        break;

    case PL_PARAM_FIXED_REFERENCE_NOTE:
        /* WP-32b: Resolver-Referenznote kommt blocklokal aus dem Snapshot. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_fixed_reference_note(s->polySwap,
                                                  (int)(value + 0.5f));
        break;

    case PL_PARAM_CONFIDENCE_GATE:
        if (s->detector != NULL)
            pl_pitch_detect_setConfidenceGate(s->detector, value);
        if (s->refDetector != NULL)
            pl_pitch_detect_setConfidenceGate(s->refDetector, value);
        if (s->midiOut != NULL)
            pl_midi_out_setGate(s->midiOut, value);
        break;

    case PL_PARAM_PITCH_THRESHOLD:
        if (s->detector != NULL)    pl_pitch_detect_setThreshold(s->detector, value);
        if (s->refDetector != NULL) pl_pitch_detect_setThreshold(s->refDetector, value);
        break;

    case PL_PARAM_MIDI_OUT_ENABLED:
        /* Wird direkt im Audio-Thread aus dem Parameter gelesen (process);
         * es gibt keinen zu spiegelnden Zielwert. */
        break;

    case PL_PARAM_MIDI_OUT_MODE:
        /* WP-87a: blocklokal im Audio-Thread gelesen (process); kein Rebuild. */
        break;

    case PL_PARAM_MPE_IN_MODE:
        /* WP-87b: blocklokal im Audio-Thread gelesen (process); kein Rebuild. */
        break;

    case PL_PARAM_BEND_RANGE:
    {
        const int range = (int)(value + 0.5f);
        if (s->midiOut != NULL)  pl_midi_out_setBendRange(s->midiOut, range);
        break;
    }

    case PL_PARAM_MPE_OUT_BEND_RANGE:
        if (s->mpeOut != NULL) pl_mpe_out_set_bend_range(s->mpeOut, (int)(value + 0.5f));
        break;

    case PL_PARAM_PITCH_SOURCE:
    {
        const int src = (int)(value + 0.5f);
        /* WP-32b: Der Resolver-Modus kommt blocklokal aus dem Snapshot. */
        atomic_store_explicit(&s->refSnapPending,
                              src == PL_SRC_REFERENCE ? 1 : 0,
                              memory_order_relaxed);
        /* WP-33: Modus-/Poly-Aktivierung nur als Wunsch; angewendet in
         * service() (set_enabled + Latch des aktiven Modus). */
        pl_instance_request_mode(s, src);
        /* WP-96b: Free/Fixed Root schalten den Vorlauf automatisch ab.
         * WP-97: Beim Wechsel in/aus Sidechain aendert sich das Auto-Ziel
         * (max(Main, Sidechain)) - neu berechnen. */
        pl_inst_sync_mode_activity_from_params(s);
        pl_inst_sync_auto_target_from_params(s);
        if (live && s->midiOut != NULL)
            pl_midi_out_request_panic(s->midiOut);
        break;
    }

    case PL_PARAM_PITCH_REFERENCE:
    {
        const int ref = (int)(value + 0.5f);
        /* WP-32b: Resolver-Referenz kommt blocklokal aus dem Snapshot. */
        if (s->polySwap != NULL) pl_poly_swap_set_reference(s->polySwap, ref);
        /* WP-96b: Fixed Root bei MIDI Mono/Poly schaltet den Vorlauf ab. */
        pl_inst_sync_mode_activity_from_params(s);
        break;
    }

    case PL_PARAM_GLIDE_MS:
        if (s->polySwap != NULL) pl_poly_swap_set_glide_ms(s->polySwap, value);
        break;

    /* WP-92: Wet-Bus Choir Tone (dB) und Portamento-Art. Beides sind reine
     * Spiegel an den Swap-Layer; die Glaettung/Anwendung laeuft im DSP. */
    case PL_PARAM_CHOIR_BASS_DB:
        if (s->polySwap != NULL)
            pl_poly_swap_set_choir_bass_db(s->polySwap, value);
        break;

    case PL_PARAM_CHOIR_AIR_DB:
        if (s->polySwap != NULL)
            pl_poly_swap_set_choir_air_db(s->polySwap, value);
        break;

    case PL_PARAM_PORTAMENTO_MODE:
        /* WP-100c: floorf, NICHT truncate: PL_PORTAMENTO_OFF ist -1, und
         * (int)(-1.0f + 0.5f) wuerde zu 0 (Overlap) abgeschnitten. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_portamento_mode(s->polySwap,
                                             (int)floorf(value + 0.5f));
        break;

    case PL_PARAM_MAX_VOICES:
        /* WP-33: Wunsch; angewendet ausschliesslich in service(). */
        pl_instance_request_max_voices(s, (int)(value + 0.5f));
        break;

    case PL_PARAM_VOICE_MIX:
        if (s->polySwap != NULL)
            pl_poly_swap_set_mix_mode(s->polySwap, (int)(value + 0.5f));
        break;

    case PL_PARAM_DRY_WET:
        /* Einziger Mischer ist die PL_Mix-Instanz der Poly-Engine. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_dry_wet(s->polySwap, value * 0.01f);
        break;

    case PL_PARAM_SPREAD:
        if (s->polySwap != NULL)
            pl_poly_swap_set_spread(s->polySwap, value * 0.01f);
        break;

    case PL_PARAM_VELOCITY_FLOOR:
        if (s->midiOut != NULL)
            pl_midi_out_setVelocityFloorDb(s->midiOut, value);
        if (s->mpeOut != NULL) pl_mpe_out_set_velocity_floor_db(s->mpeOut, value);
        break;

    case PL_PARAM_VELOCITY_CEILING:
        if (s->midiOut != NULL)
            pl_midi_out_setVelocityCeilingDb(s->midiOut, value);
        if (s->mpeOut != NULL) pl_mpe_out_set_velocity_ceiling_db(s->mpeOut, value);
        break;

    case PL_PARAM_ENGINE_MOTOR:
        /* WP-48b: Der Motorwechsel ist ein Swap-Reconfigure. Wie bei FFT/
         * Oversampling ist das hier nur der Wunsch; gebaut und ueberblendet
         * wird ausschliesslich in service() (Control-Thread). */
        pl_instance_set_motor(s, (int)(value + 0.5f));
        break;

    case PL_PARAM_FORMANT_SHIFT:
        /* WP-62: Direkt gespiegelt (atomar) - die LPC-Kette liest den Wert
         * selbst, es gibt nichts neu zu bauen. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_formant_shift(s->polySwap,
                                           (double)value * 0.01);
        break;

    case PL_PARAM_FORMANT_MIX:
        /* WP-70a: Praegestaerke der Formant-Stufe, ebenfalls direkt. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_formant_mix(s->polySwap,
                                         (double)value * 0.01);
        break;

    case PL_PARAM_PITCH_MIN_HZ:
        /* WP-62-Rest: Detektor-Suchbereich, direkt (atomar).
         * WP-97: wirkt NUR auf Input 1 (Main); Input 2 hat eigene Parameter. */
        if (s->detector != NULL)
            pl_pitch_detect_setMinHz(s->detector, value);
        /* WP-96b: Pitch Min ist Teil der Fenstergeometrie -> Auto-Ziel neu. */
        pl_inst_sync_auto_target_from_params(s);
        break;

    case PL_PARAM_PITCH_MAX_HZ:
        if (s->detector != NULL)
            pl_pitch_detect_setMaxHz(s->detector, value);
        break;

    case PL_PARAM_LPC_ORDER:
        /* WP-62-Rest: LPC-Ordnung; nur Schleifengrenzen, keine Allokation. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_lpc_order(s->polySwap, (int)(value + 0.5f));
        break;

    case PL_PARAM_TRACKING_RESPONSIVENESS:
        /* WP-62-Rest: Zeitverhalten der F0-Nachfuehrung, direkt (atomar). */
        if (s->detector != NULL)
            pl_pitch_detect_setResponsiveness(s->detector, value);
        if (s->refDetector != NULL)
            pl_pitch_detect_setResponsiveness(s->refDetector, value);
        break;

    case PL_PARAM_FORMANT_MODE:
        /* WP-61: Betriebsart der Formant-Stufe. Wie Phase-Lock nur ein
         * Wunsch; angewendet wird er im Control-Thread (apply_requests).
         * Die Umschaltblende im Poly-/PSOLA-Pfad bleibt unveraendert. */
        pl_instance_set_formant_mode(s, (int)(value + 0.5f));
        break;

    case PL_PARAM_PSYNC_WINDOW_MS:
        /* Pitch-synchrone FFT: Fensterobergrenze. Aendert FFT/Latenz, daher
         * ein Reconfigure-Wunsch (angewendet im Control-Thread). */
        if (s->polySwap != NULL)
            pl_poly_swap_set_psync_window_ms(s->polySwap, (int)(value + 0.5f));
        break;

    case PL_PARAM_PITCH_WHEEL_RANGE:
        pl_bend_set_range(&s->bend, (int)(value + 0.5f));
        break;

    case PL_PARAM_VELOCITY_DEPTH:
        if (s->polySwap != NULL)
            pl_poly_swap_set_velocity_depth(s->polySwap, value * 0.01f);
        break;

    case PL_PARAM_MOD_DEPTH_CENTS:
        if (s->polySwap != NULL)
            pl_poly_swap_set_mod_depth_cents(s->polySwap, value);
        break;

    case PL_PARAM_AFTERTOUCH_MODE:
        if (s->polySwap != NULL)
            pl_poly_swap_set_aftertouch_mode(s->polySwap, (int)(value + 0.5f));
        break;

    case PL_PARAM_MULTIRES_SHORT_FFT:
        /* Paket F.1c: Hochband-FFT-Wahl. Aendert Multi-Res-Aufbau bei aktivem
         * Multi-Res-Motor als Hintergrund-Rebuild via Poly-Swap. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_multires_short_fft(s->polySwap,
                                                (int)(value + 0.5f));
        break;

    case PL_PARAM_MULTIRES_SPLIT_HZ:
        if (s->polySwap != NULL)
            pl_poly_swap_set_multires_split_hz(s->polySwap, value);
        break;

    case PL_PARAM_BEATBOX_BYPASS:
        if (s->polySwap != NULL)
            pl_poly_swap_set_beatbox_bypass(s->polySwap,
                                            (int)(value + 0.5f));
        break;

    case PL_PARAM_FORMANT_MODEL:
        if (s->polySwap != NULL)
            pl_poly_swap_set_formant_model(s->polySwap,
                                           (int)(value + 0.5f));
        break;

    case PL_PARAM_FORMANT_LOOKAHEAD:
        /* WP-111: Latenzaenderung -> Poly-Swap-Rebuild (klickfrei). */
        if (s->polySwap != NULL)
            pl_poly_swap_set_formant_lookahead(s->polySwap,
                                               (value >= 0.5f) ? 1 : 0);
        break;

    /* WP-118: Pitch Snap/Pull wirken auch in MIDI Mono/Poly (Target Note);
     * Spiegel fuer die Poly-Engine setzen, blocklokal bleibt der Snapshot. */
    case PL_PARAM_HARMONY_TRACK:
        if (s->polySwap != NULL)
            pl_poly_swap_set_pitch_snap(s->polySwap, value);
        break;
    case PL_PARAM_HARMONY_PULL_SEC:
        if (s->polySwap != NULL)
            pl_poly_swap_set_pitch_pull(s->polySwap, value);
        break;

    /* WP-81a: Harmony-Parameter werden blocklokal aus dem Snapshot gelesen
     * (kein Modulzustand, kein Reconfigure). Der Setter spiegelt nur. */
    case PL_PARAM_HARMONY_KEY:
    case PL_PARAM_HARMONY_SCALE:
    case PL_PARAM_HARMONY_VOICING:
    case PL_PARAM_HARMONY_CHORD_HOLD:
    case PL_PARAM_HARMONY_AVOID_LEAD:
    case PL_PARAM_HARMONY_MOTION:
    case PL_PARAM_HARMONY_SLOT_1:
    case PL_PARAM_HARMONY_SLOT_2:
    case PL_PARAM_HARMONY_SLOT_3:
    case PL_PARAM_HARMONY_SLOT_4:
    case PL_PARAM_HARMONY_SLOT_5:
    case PL_PARAM_HARMONY_SLOT_6:
    case PL_PARAM_HARMONY_SLOT_7:
    case PL_PARAM_HARMONY_SLOT_8:
    case PL_PARAM_HARMONY_SLOT_9:
    case PL_PARAM_HARMONY_SLOT_10:
    case PL_PARAM_HARMONY_SLOT_11:
    case PL_PARAM_HARMONY_SLOT_12:
    case PL_PARAM_HARMONY_SLOT_13:
    case PL_PARAM_HARMONY_SLOT_14:
    case PL_PARAM_HARMONY_SLOT_15:
    case PL_PARAM_HARMONY_SLOT_16:
    /* WP-100: Voice Unison wird ebenfalls blocklokal aus dem Snapshot
     * gelesen (kein Modulzustand, kein Reconfigure). */
    case PL_PARAM_VOICE_UNISON:
    /* WP-99: Die Fixed-Stack-Slots und der Fill-Schalter werden ebenfalls
     * blocklokal aus dem Snapshot gelesen (kein Modulzustand, kein
     * Reconfigure; nur die Audio-Thread-Stimmenaufloesung nutzt sie). */
    case PL_PARAM_STACK_SLOT_1:
    case PL_PARAM_STACK_SLOT_2:
    case PL_PARAM_STACK_SLOT_3:
    case PL_PARAM_STACK_SLOT_4:
    case PL_PARAM_STACK_SLOT_5:
    case PL_PARAM_STACK_SLOT_6:
    case PL_PARAM_STACK_SLOT_7:
    case PL_PARAM_STACK_SLOT_8:
    case PL_PARAM_STACK_FILL:
        break;

    /* WP-82/WP-99c: Voice-Humanizing (LIVE und RESYNC identisch; nur
     * Spiegel). */
    case PL_PARAM_HUMANIZE_AMOUNT:
    case PL_PARAM_HUMANIZE_TIMING_MS:
    case PL_PARAM_HUMANIZE_DETUNE_CENTS:
    case PL_PARAM_HUMANIZE_SCOOP:
    case PL_PARAM_HUMANIZE_DYNAMICS:
    case PL_PARAM_HUMANIZE_FORMANT_SPREAD:
    case PL_PARAM_HUMANIZE_RETRIGGER_MS:
    /* WP-110b: Voice Character laeuft jetzt ueber denselben Humanizer-Pfad
     * (Humanize Amount * Voice Character), wie Formant Spread. */
    case PL_PARAM_VOICE_CHARACTER:
        pl_inst_apply_humanize_from_params(s);
        break;

    /* WP-114b: Audio Freeze & ADSR. Freeze-Konfiguration wird blocklokal im
     * process()-Pfad aus dem Snapshot angewandt; ADSR wird zusaetzlich live
     * an den Swap-Layer gespiegelt (kein Rebuild, 0 ms Latenz). */
    case PL_PARAM_FREEZE_ACTIVE:
    case PL_PARAM_FREEZE_MODE:
    case PL_PARAM_FREEZE_PITCH_FOLLOW:
    case PL_PARAM_FREEZE_XFADE_PCT:
    case PL_PARAM_FREEZE_AUTO_LEVEL:
    case PL_PARAM_SUSTAIN_MODE:
    case PL_PARAM_FREEZE_MIDI_CC:
        break;
    case PL_PARAM_ENV_ATTACK_MS:
    case PL_PARAM_ENV_DECAY_MS:
    case PL_PARAM_ENV_SUSTAIN_PCT:
    case PL_PARAM_ENV_RELEASE_MS:
        pl_inst_apply_env_from_params(s);
        break;

    /* WP-95: Quellprofil und Eingangs-Pegelgate direkt am Detektor
     * (atomare Setter; kein Reconfigure, kein zusaetzlicher Zustand).
     * WP-97: wirken NUR auf Input 1 (Main). Input 2 hat eigene REF_*-Parameter. */
    case PL_PARAM_DETECTION_PROFILE:
        if (s->detector != NULL)
            pl_pitch_detect_setProfile(s->detector, (int)(value + 0.5f));
        /* WP-96b: Profil ist Teil der Fenstergeometrie -> Auto-Ziel neu. */
        pl_inst_sync_auto_target_from_params(s);
        break;

    case PL_PARAM_LEVEL_GATE_DB:
        if (s->detector != NULL)
            pl_pitch_detect_setRmsGateDb(s->detector, value);
        break;

    /* WP-97: Input 1 (Main) Detektor-Verfahren. */
    case PL_PARAM_PITCH_DETECTOR:
        if (s->detector != NULL)
            pl_pitch_detect_setDetector(s->detector, (int)(value + 0.5f));
        pl_inst_sync_auto_target_from_params(s);
        break;

    /* WP-97: getrennte Input-2-(Sidechain-)Konfiguration. */
    case PL_PARAM_REF_PITCH_DETECTOR:
        if (s->refDetector != NULL)
            pl_pitch_detect_setDetector(s->refDetector, (int)(value + 0.5f));
        pl_inst_sync_auto_target_from_params(s);
        break;

    case PL_PARAM_REF_DETECTION_PROFILE:
        if (s->refDetector != NULL)
            pl_pitch_detect_setProfile(s->refDetector, (int)(value + 0.5f));
        pl_inst_sync_auto_target_from_params(s);
        break;

    case PL_PARAM_REF_PITCH_MIN_HZ:
        if (s->refDetector != NULL)
            pl_pitch_detect_setMinHz(s->refDetector, value);
        pl_inst_sync_auto_target_from_params(s);
        break;

    case PL_PARAM_REF_PITCH_MAX_HZ:
        if (s->refDetector != NULL)
            pl_pitch_detect_setMaxHz(s->refDetector, value);
        break;

    case PL_PARAM_REF_LEVEL_GATE_DB:
        if (s->refDetector != NULL)
            pl_pitch_detect_setRmsGateDb(s->refDetector, value);
        break;

    /* WP-96: Detector Sync ist ein Reconfigure-Wunsch (Latenz!), Wet Attack
     * Swell ein live-atomarer Spiegel. Beide laufen ueber den Poly-Swap.
     * WP-96b: Die Betriebsart entscheidet, welches Ziel ueberhaupt wirkt. */
    case PL_PARAM_DETECTOR_SYNC_MODE:
        if (s->polySwap != NULL)
            pl_poly_swap_set_detector_sync_mode(s->polySwap,
                                                (int)(value + 0.5f));
        break;

    case PL_PARAM_DETECTOR_SYNC_MS:
        if (s->polySwap != NULL)
            pl_poly_swap_set_detector_sync_ms(s->polySwap, value);
        break;

    case PL_PARAM_WET_ATTACK_SWELL_MS:
        if (s->polySwap != NULL)
            pl_poly_swap_set_wet_attack_swell_ms(s->polySwap, value);
        break;

    case PL_PARAM_COUNT:
        break;
    }
}

void pl_inst_apply_parameter_from_params(PL_Instance* s, PL_ParamId id, int mode)
{
    pl_inst_apply_parameter(s, id, pl_inst_pget(s, id), mode);
}

void pl_inst_apply_all_parameters(PL_Instance* s, int mode)
{
    int i;
    const int count = pl_params_count();
    for (i = 0; i < count; ++i)
        pl_inst_apply_parameter_from_params(s, (PL_ParamId)i, mode);
}

/* ------------------------------------------------------------------ */
/*        Anforderungen anwenden (NUR Control-Thread, WP-33)          */
/* ------------------------------------------------------------------ */

/* WP-45 / Paket E.3: Phase-Lock-Modus auf den Poly-Motor anwenden.
 * Reines Flag (keine Allokation, kein Umbau); Poly-Swap haelt einen Spiegel,
 * den spaeter gebaute Engines erben. Nur Control-Thread.
 * `mode`: 0 = Aus, 1 = Phase-Lock, 2 = Gebiet. */
void pl_inst_apply_phase_lock(PL_Instance* s, int mode)
{
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;

    if (s->polySwap != NULL)
        pl_poly_swap_set_phase_lock_mode(s->polySwap, mode);
}

/* WP-60: Formant-Betriebsart auf den Poly-Motor anwenden. Reines Flag
 * (keine Allokation, kein Umbau); Poly-Swap haelt einen Spiegel, den spaeter
 * gebaute Engines erben. Nur Control-Thread.
 * `mode`: 0 = Ignore, 1 = Preserve, 2 = Remove. */
void pl_inst_apply_formant(PL_Instance* s, int mode)
{
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;

    if (s->polySwap != NULL)
        pl_poly_swap_set_formant_mode(s->polySwap, mode);
}

/* Wendet je Kategorie HOECHSTENS einen Wunsch an - und zwar den zuletzt
 * gesetzten ("letzter gewinnt"). Aufrufer: pl_instance_service(), prepare()
 * und resync(); alle laufen auf dem Control-Thread. Hier wird gebaut/umgebaut;
 * der Audio-Thread ruft diese Funktion NIE auf.
 * Rueckgabe: Anzahl tatsaechlich angewendeter Kategorien (0..PL_RQ_COUNT). */
int pl_inst_apply_requests(PL_Instance* s)
{
    int applied = 0;

    /* 1. ENGINE (FFT/Oversampling): reiner Wunsch an die Swap-Engine; gebaut
     *    wird budgetiert in service()/collect_garbage. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_ENGINE];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int fftIdx =
                pl_inst_clamp(atomic_load_explicit(&r->a, memory_order_relaxed), 0, 3);
            const int osIdx =
                pl_inst_clamp(atomic_load_explicit(&r->b, memory_order_relaxed), 0, 1);
            if (s->polySwap != NULL) {
                pl_poly_swap_reconfigure(s->polySwap,
                    pl_params_fft_size_from_index(fftIdx),
                    pl_params_oversampling_from_index(osIdx));
            }
            atomic_store_explicit(&r->activeA, fftIdx, memory_order_relaxed);
            atomic_store_explicit(&r->activeB, osIdx, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 2. CHANNELS: im Poly-Pfad bleibt ein Kanalwunsch latent. Die
     *    Swap-Engine laeuft mit der Aufbau-Kanalzahl; der Wunsch wird nur als
     *    aktiv verbucht (Diagnose/Stats), es wird nichts umgebaut. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_CHANNELS];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int ch =
                pl_inst_clamp(atomic_load_explicit(&r->a, memory_order_relaxed),
                         1, PL_INSTANCE_MAX_CHANNELS);
            atomic_store_explicit(&r->activeA, ch, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 3. MAX_VOICES */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_MAX_VOICES];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int mv =
                pl_inst_clamp(atomic_load_explicit(&r->a, memory_order_relaxed),
                         1, PL_MAX_VOICES);
            if (s->polySwap != NULL)
                pl_poly_swap_set_max_voices(s->polySwap, mv);
            atomic_store_explicit(&r->activeA, mv, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 4. MODE: Poly-Aktivierung. Der AKTIVE Modus wird genau hier gesetzt und
     *    ist die Grundlage der Latenz-Hoheit (active_is_poly).
     *    WP-46 Schritt 3/4/5: FREE, REFERENCE und MIDI_MONO nutzen den
     *    Poly-Motor mit EINER wirksamen Stimme. FREE erzwingt das Gate offen
     *    (Dauer-Haltenote), REFERENCE laesst es "voiced" folgen, MIDI_MONO
     *    bleibt neutral (Gate aus den gehaltenen Noten). MIDI_POLY bleibt
     *    unveraendert (neutral, volle Stimmenzahl).
     *    WP-46 Schritt 6: Die Gate-Entscheidung faellt AUSSCHLIESSLICH hier
     *    (einziger Gate-Wunsch im Produktivpfad); einen zweiten Gate-Ort im
     *    Audio-Pfad gibt es nicht mehr. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_MODE];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int src =
                pl_inst_clamp(atomic_load_explicit(&r->a, memory_order_relaxed),
                         PL_SRC_FREE, PL_SRC_FIXED_STACK);
            if (s->polySwap != NULL) {
                pl_poly_swap_set_enabled(s->polySwap,
                                         pl_inst_mode_uses_poly_engine(src));
                if (src == PL_SRC_FREE) {
                    /* Gate offen; genau eine wirksame Stimme (Haltenote). */
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_FORCE_OPEN);
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 1);
                } else if (src == PL_SRC_REFERENCE) {
                    /* WP-46 Schritt 5: Gate folgt dem tonalen Eingang
                     * (voiced), eine wirksame Stimme (Dauer-Haltenote). Der
                     * Referenzfaktor kommt blockweise als Override. */
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_FROM_VOICED);
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 1);
                } else if (src == PL_SRC_MIDI_MONO) {
                    /* WP-46 Schritt 4: "MIDI_POLY mit genau einer Stimme".
                     * Gate neutral (aus den gehaltenen Noten, wie im
                     * Poly-Pfad), harte Obergrenze 1 - kein Motortausch
                     * zwischen MIDI_MONO und MIDI_POLY, nur die Grenze
                     * unterscheidet sich. WP-100: mit Voice Unison aktiv
                     * entfaellt die Ein-Stimmen-Grenze (maxVoices gilt). */
                    const int uMode = pl_inst_clamp(
                        (int)(pl_inst_pget(s, PL_PARAM_VOICE_UNISON) + 0.5f),
                        PL_UNISON_OFF, PL_UNISON_MAX);
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_NEUTRAL);
                    pl_poly_swap_set_voice_ceiling(s->polySwap,
                                                   (uMode == PL_UNISON_OFF)
                                                       ? 1 : 0);
                } else if (src == PL_SRC_HARMONY_SCALE
                           || src == PL_SRC_HARMONY_CHORD
                           || src == PL_SRC_FIXED_STACK) {
                    /* WP-81a/WP-81b/WP-99: audio-getrieben wie FREE; das
                     * Wet-Gate bleibt offen, die Stimmenzahl folgt dem
                     * Snapshot (Fixed Stack: Max Voices 1..16). */
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_FORCE_OPEN);
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 0);
                } else {
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_NEUTRAL);
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 0);
                }
                /* Beim Verlassen von REFERENCE darf kein gueltiger Override
                 * stehen bleiben (sonst wuerde der naechste Modus die
                 * Notenmathematik umgehen). REFERENCE setzt ihn im ersten
                 * Audioblock selbst wieder. */
                if (src != PL_SRC_REFERENCE) {
                    int v;
                    for (v = 0; v < PL_MAX_VOICES; ++v)
                        pl_poly_swap_set_voice_factor_override(s->polySwap, v,
                                                               1.0f, 0);
                }
            }
            atomic_store_explicit(&r->activeA, src, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 5. PHASE_LOCK (WP-45, experimentell): kein Umbau, nur ein Modus auf
     *    den Poly-Swap, damit der Schalter in allen Modi wirkt. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_PHASE_LOCK];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int mode = pl_inst_clamp(
                atomic_load_explicit(&r->a, memory_order_relaxed),
                SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
                SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX);
            pl_inst_apply_phase_lock(s, mode);
            atomic_store_explicit(&r->activeA, mode, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 6b. MOTOR (WP-48b, experimentell): waehlbarer Stimmen-Motor. Der Wechsel
     *     ist ein Reconfigure-Wunsch; der Swap baut/primt/tauscht klickfrei und
     *     meldet danach die Latenz des aktiven Motors. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_MOTOR];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int motor = pl_inst_clamp(
                atomic_load_explicit(&r->a, memory_order_relaxed),
                0, PL_VOICE_MOTOR_MULTIRES);
            if (s->polySwap != NULL)
                pl_poly_swap_set_motor(s->polySwap, motor);
            atomic_store_explicit(&r->activeA, motor, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 6. FORMANT (WP-60, experimentell): kein Umbau, nur ein Modus auf den
     *    Poly-Swap (gleiches Muster wie PHASE_LOCK). */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_FORMANT];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int mode = pl_inst_clamp(
                atomic_load_explicit(&r->a, memory_order_relaxed),
                SPARTA_PITCH_SHIFT_FORMANT_IGNORE,
                SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX);
            pl_inst_apply_formant(s, mode);
            atomic_store_explicit(&r->activeA, mode, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    return applied;
}

/* ------------------------------------------------------------------ */
/*                              Lifecycle                             */
/* ------------------------------------------------------------------ */


void pl_instance_set_param(PL_Instance* s, PL_ParamId id, double value)
{
    if (s == NULL || (int)id < 0 || (int)id >= PL_PARAM_COUNT)
        return;
    /* WP-30.2: Setter schreibt NUR den Atomik-Spiegel (Ziel der Modul-Setter)
     * und den Modulzustand - NICHT den Block. Den Block besitzt allein
     * begin_block() im Audio-Thread; so gibt es keinen konkurrierenden
     * Schreiber auf dem blocklokalen Lesepfad. */
    pl_inst_pset(s, id, (float)value);
    pl_inst_apply_parameter(s, id, (float)value, PL_MODE_LIVE);
}

void pl_instance_resync(PL_Instance* s, const PL_ParamBlock* values)
{
    if (s == NULL)
        return;
    pl_inst_store_resync_params(s, values);
    pl_inst_apply_all_parameters(s, PL_MODE_RESYNC);
    /* WP-33: alle Wuensche sofort anwenden (Control-Thread), damit ein
     * geladener Zustand nicht auf einen Timer-Service warten muss. */
    pl_inst_apply_requests(s);
    /* WP-45: Phase-Lock-Zustand bleibt ausserhalb des States; nach einem
     * Resync trotzdem auf die Engine durchziehen. */
    pl_inst_apply_phase_lock(s, atomic_load_explicit(&s->req[PL_RQ_PHASE_LOCK].a,
                                             memory_order_relaxed));
    /* WP-60: Formant-Betriebsart ebenfalls (nicht Teil des States). */
    pl_inst_apply_formant(s, atomic_load_explicit(&s->req[PL_RQ_FORMANT].a,
                                          memory_order_relaxed));
}

PL_RT_NONBLOCKING void pl_instance_begin_block(PL_Instance* s, const PL_ParamBlock* values)
{
    if (s == NULL || values == NULL)
        return;
    /* WP-30.2: vollstaendigen Snapshot (Werte + generation) uebernehmen.
     * Dies ist der EINZIGE Schreiber des Blockzustands im Audio-Thread und
     * zugleich der alleinige Parameter-Lesepfad von process(). Der Atomik-
     * Spiegel `param[]` wird hier bewusst NICHT mehr gespiegelt - er ist nur
     * noch Ziel der Modul-Setter (apply_parameter). */
    s->block = *values;
    s->seenResyncSeq = atomic_load_explicit(&s->resyncSeq,
                                            memory_order_acquire);
}

/* FFT-Groesse -> Parameter-/Choice-Index (0..3). -1 = unbekannt. */
static int fft_index_from_size(int fftSize)
{
    int i;
    for (i = 0; i < 4; ++i)
        if (pl_params_fft_size_from_index(i) == fftSize)
            return i;
    return -1;
}

/* Ueberabtastfaktor (4/8) -> Choice-Index (0..1). -1 = unbekannt. */
static int osamp_index_from_value(int osamp)
{
    int i;
    for (i = 0; i < 2; ++i)
        if (pl_params_oversampling_from_index(i) == osamp)
            return i;
    return -1;
}

void pl_instance_request_engine(PL_Instance* s, int fftSize, int osamp)
{
    int fi, oi;
    if (s == NULL)
        return;
    fi = fft_index_from_size(fftSize);
    if (fi < 0)
        return;                        /* unbekannte Groesse: Wunsch bleibt */
    oi = osamp_index_from_value(osamp);
    if (oi < 0)
        oi = atomic_load_explicit(&s->req[PL_RQ_ENGINE].b, memory_order_relaxed);
    pl_inst_req_set(s, PL_RQ_ENGINE, fi, oi);
}

void pl_instance_request_reconfigure(PL_Instance* s, int fftSize, int osamp)
{
    pl_instance_request_engine(s, fftSize, osamp);
}

void pl_instance_request_channels(PL_Instance* s, int channels)
{
    if (s == NULL)
        return;
    pl_inst_req_set(s, PL_RQ_CHANNELS,
            pl_inst_clamp(channels, 1, PL_INSTANCE_MAX_CHANNELS), 0);
}

void pl_instance_request_max_voices(PL_Instance* s, int maxVoices)
{
    if (s == NULL)
        return;
    pl_inst_req_set(s, PL_RQ_MAX_VOICES, pl_inst_clamp(maxVoices, 1, PL_MAX_VOICES), 0);
}

void pl_instance_request_mode(PL_Instance* s, int source)
{
    if (s == NULL)
        return;
    pl_inst_req_set(s, PL_RQ_MODE,
            pl_inst_clamp(source, PL_SRC_FREE, PL_SRC_FIXED_STACK), 0);
}

/* WP-45 / Paket E.3: nur ein atomarer Wunsch; Anwendung in service().
 * Gilt fuer den Poly-Swap (alle Modi). `mode`: 0 = Aus, 1 = Phase-Lock,
 * 2 = Gebiet; ausserhalb 0..2 wird begrenzt. */
void pl_instance_set_phase_lock(PL_Instance* s, int mode)
{
    if (s == NULL)
        return;
    mode = pl_inst_clamp(mode, SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
                    SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX);
    pl_inst_req_set(s, PL_RQ_PHASE_LOCK, mode, 0);
}

int pl_instance_get_phase_lock(const PL_Instance* s)
{
    if (s == NULL)
        return SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    return pl_inst_clamp(
        atomic_load_explicit(&s->req[PL_RQ_PHASE_LOCK].a,
                             memory_order_relaxed),
        SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
        SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX);
}

/* WP-60 (experimentell): nur ein atomarer Wunsch; Anwendung in service().
 * Gilt fuer den Poly-Swap (alle Modi). */
void pl_instance_set_formant_mode(PL_Instance* s, int mode)
{
    if (s == NULL)
        return;
    mode = pl_inst_clamp(mode, SPARTA_PITCH_SHIFT_FORMANT_IGNORE,
                    SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX);
    pl_inst_req_set(s, PL_RQ_FORMANT, mode, 0);
}

int pl_instance_get_formant_mode(const PL_Instance* s)
{
    if (s == NULL)
        return SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    return pl_inst_clamp(
        atomic_load_explicit(&s->req[PL_RQ_FORMANT].a,
                             memory_order_relaxed),
        SPARTA_PITCH_SHIFT_FORMANT_IGNORE,
        SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX);
}

/* WP-62: Formant-Shift-Ratio 0..1 fuer den LPC-Pfad. 1.0 haelt die
 * Spektralhuelle an ihrem Platz (Formant-Erhalt), 0.0 laesst sie mit der
 * Tonhoehe wandern (Chipmunk-Effekt). Direkt auf den Swap gespiegelt - kein
 * Rebuild noetig, die LPC-Kette liest den Wert selbst. */
void pl_instance_set_formant_shift(PL_Instance* s, double ratio)
{
    if (s == NULL || s->polySwap == NULL)
        return;
    pl_poly_swap_set_formant_shift(s->polySwap, ratio);
}

double pl_instance_get_formant_shift(const PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return 1.0;
    return pl_poly_swap_get_formant_shift(s->polySwap);
}

/* WP-70a: Praegestaerke der Formant-Stufe (1.0 = voll, 0.0 = neutral). */
void pl_instance_set_formant_mix(PL_Instance* s, double mix)
{
    if (s == NULL || s->polySwap == NULL)
        return;
    pl_poly_swap_set_formant_mix(s->polySwap, mix);
}

double pl_instance_get_formant_mix(const PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return 1.0;
    return pl_poly_swap_get_formant_mix(s->polySwap);
}

/* WP-48b/Paket D/Paket F: 0 = Vocoder (Default), 1 = PSOLA, 2 = Pitch-Sync FFT,
 * 3 = WSOLA, 4 = Multi-Res FFT. Nur ein atomarer Wunsch; angewendet im
 * Control-Thread als Swap-Reconfigure. Gespeist wird er aus dem Parameter
 * `engineMotor`; der direkte Aufruf bleibt fuer Tests und spaetere Adapter
 * erhalten. */
void pl_instance_set_motor(PL_Instance* s, int motor)
{
    if (s == NULL)
        return;
    pl_inst_req_set(s, PL_RQ_MOTOR, pl_inst_clamp(motor, 0, PL_VOICE_MOTOR_MULTIRES), 0);
}

int pl_instance_get_motor(const PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return 0;
    return pl_poly_swap_get_motor(s->polySwap);
}

void pl_instance_request_panic(PL_Instance* s)
{
    if (s == NULL)
        return;
    /* WP-81f: Ein explizit angeforderter Panic (Transport/Bypass/State-Load)
     * soll einen gehaltenen Akkord loeschen. Interne Reconfig-Panics laufen
     * direkt ueber pl_midi_out_request_panic und setzen dieses Flag nicht. */
    atomic_store_explicit(&s->panicClearsChord, 1, memory_order_relaxed);
    if (s->midiOut != NULL)
        pl_midi_out_request_panic(s->midiOut);
}

/* ------------------------------------------------------------------ */
/*                            Audio-Pfad                              */
/* ------------------------------------------------------------------ */

/* Audio-Aufruf der aktiven Poly-Engine ueber den Swap-Layer. Hier findet
 * KEINE eigene Logik statt (kein Gate, kein Faktor, keine Segmentierung);
 * die Event-Segmentierung bleibt Kern-Aufgabe. */
