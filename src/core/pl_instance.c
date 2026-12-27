/*
 * PitchLab - PL_Instance: lifecycle, service loop, latency & diagnostics
 * (WP-121 Stage 4 split from monolithic pl_instance.c).
 */

#include "pl_instance_internal.h"

int pl_inst_latency_from_active(const PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return 0;
    return pl_poly_swap_get_latency(s->polySwap);
}

/* Latenz des aktiven Pfads berechnen und atomar zwischenspeichern. */
int pl_inst_compute_latency(PL_Instance* s)
{
    const int latency = pl_inst_latency_from_active(s);
    atomic_store_explicit(&s->uiLatency, latency, memory_order_relaxed);
    return latency;
}

/* WP-87a polish: detector-compensated MIDI delay. Detector-driven MIDI-Out
 * paths already wait D_det before the detector reports a note; only the
 * remaining audio latency L_audio - D_det keeps MIDI aligned with the
 * pitch-shifted audio. Fixed Root MIDI originates at t = 0 and keeps the
 * full L_audio. `pl_instance_latency()` itself is NOT changed. */
int pl_inst_compute_midi_delay_samples(const PL_Instance* s)
{
    int audioLat;
    int midiMode;
    int src;
    int ref;
    int isFixedRootVoices;
    int det;
    int prof;
    float minHz;
    float detMs;
    int detSamples;

    if (s == NULL) return 0;
    audioLat = pl_inst_latency_from_active(s);
    if (audioLat <= 0 || !(s->sampleRate > 0.0)) return 0;

    midiMode = pl_inst_clamp((int)(pl_inst_pget(s, PL_PARAM_MIDI_OUT_MODE) + 0.5f), 0, 2);
    src = pl_inst_clamp((int)(pl_inst_pget(s, PL_PARAM_PITCH_SOURCE) + 0.5f), PL_SRC_FREE,
                        PL_SRC_FIXED_STACK);
    ref = pl_inst_clamp((int)(pl_inst_pget(s, PL_PARAM_PITCH_REFERENCE) + 0.5f), 0, 1);
    isFixedRootVoices =
        (midiMode != PL_MIDI_OUT_MODE_PITCH_DETECT &&
         (src == PL_SRC_MIDI_MONO || src == PL_SRC_MIDI_POLY) && ref == PL_REF_FIXED_A4)
            ? 1
            : 0;
    if (isFixedRootVoices) return audioLat;

    det = (int)(pl_inst_pget(s, PL_PARAM_PITCH_DETECTOR) + 0.5f);
    prof = (int)(pl_inst_pget(s, PL_PARAM_DETECTION_PROFILE) + 0.5f);
    minHz = pl_inst_pget(s, PL_PARAM_PITCH_MIN_HZ);
    detMs = pl_pitch_detect_nominal_sync_ms(det, prof, minHz);
    detSamples = (detMs > 0.0f && isfinite(detMs))
                     ? (int)floor((double)detMs * 0.001 * s->sampleRate + 0.5)
                     : 0;
    return (audioLat > detSamples) ? (audioLat - detSamples) : 0;
}

/* ------------------------------------------------------------------ */
/*                 Parameter-Anwendung (WP-20 Teil B)                 */
/* ------------------------------------------------------------------ */

/* WP-32b/WP-40: Die Quellkonfiguration wird NICHT aus den Settern heraus
 * aufgeloest. Im laufenden Betrieb schreibt der Audio-Thread sie einmal pro
 * Block in PL_AnalysisFrame; der Verarbeitungspfad liest sie von dort.
 * Die Modul-Setter (apply_parameter) spiegeln daher nur noch die
 * nicht-aufloesenden Ziele (Detektor, MIDI-Out, Poly-Swap). */

/* WP-97: Auto-Ziel aus der nicht automatisierbaren Detektor-Geometrie
 * (Verfahren + Profil + Pitch Min). Reine Spiegel-Operation am Swap-Layer;
 * einen Rebuild fordert der Swap nur im AUTO-Modus und nur bei echter
 * Aenderung an. Im Sidechain-Modus gilt max(Main, Sidechain), weil beide
 * Detektoren zugleich live liefern muessen. */

PL_Instance* pl_instance_create(void)
{
    PL_Instance* s = (PL_Instance*)calloc(1, sizeof(PL_Instance));
    int i;
    if (s == NULL)
        return NULL;

    atomic_init(&s->prepared, 0);
    atomic_init(&s->polyPrepared, 0);
    atomic_init(&s->resyncSeq, 0u);
    s->seenResyncSeq = 0u;

    s->detector    = pl_pitch_detect_create();
    s->refDetector = pl_pitch_detect_create();
    s->refTrack    = pl_reference_track_create();
    s->midiOut     = pl_midi_out_create();
    s->mpeOut = pl_mpe_out_create();
    s->midiDelay = pl_midi_delay_create(8192);
    s->prevMidiOutMode = PL_MIDI_OUT_MODE_PITCH_DETECT;
    s->polySwap    = pl_poly_swap_create();
    s->freeze      = pl_freeze_create();
    atomic_init(&s->freezeUiHold, 0);
    atomic_init(&s->freezeUiClear, 0);
    s->prevSustainMode = 0;
    s->freezePedalDown = 0;
    s->freezeCcDown = 0;
    s->freezeCcTracked = 0;
    s->freezeHoldAnyPrev = 0;
    s->prevFreezeState = PL_FREEZE_STATE_LIVE;
    s->freezeCapturedF0 = 0.0f;
    s->freezeLiveLastF0 = 0.0f;
    s->freezeLastDetF0 = 0.0f;
    s->freezeRecLogF0Sum = 0.0f;
    s->freezeRecLogF0Weight = 0.0f;
    s->freezeFollowDetSent = 0;
    s->midiEnvRms = 0.0f;

    pl_bend_init(&s->bend, 48000.0);

    atomic_init(&s->refSnapPending, 0);

    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        const float v = (d != NULL) ? (float)d->def : 0.0f;
        atomic_init(&s->param[i], v);
        s->block.value[i] = v;
    }
    s->block.generation = 0;

    atomic_init(&s->uiSeq, 0u);
    atomic_init(&s->uiF0, 0.0f);
    atomic_init(&s->uiConfidence, 0.0f);
    atomic_init(&s->uiCents, 0.0f);
    atomic_init(&s->uiEffectiveFactor, 1.0f);
    atomic_init(&s->uiDetectedNote, -1);
    atomic_init(&s->uiVoiced, 0);
    atomic_init(&s->uiMidiNote, -1);
    atomic_init(&s->uiBend14, 8192);
    atomic_init(&s->uiMidiOutActiveVoices, 0);
    atomic_init(&s->uiMidiOutClippedVoices, 0);
    atomic_init(&s->uiMidiInHeldVoices, 0);
    atomic_init(&s->uiVoiceLimitOverflow, 0);
    atomic_init(&s->uiMpeInZoneActive, 0);
    atomic_init(&s->uiLatency, 0);
    atomic_init(&s->uiPlayedNote, -1);
    atomic_init(&s->uiRefF0, 0.0f);
    atomic_init(&s->uiRefCents, 0.0f);
    atomic_init(&s->uiRefNote, -1);
    atomic_init(&s->uiRefActive, 0);
    atomic_init(&s->uiRefVoiced, 0);
    atomic_init(&s->uiRefValid, 0);
    atomic_init(&s->uiRefEver, 0);
    atomic_init(&s->uiActiveVoices, 0);
    for (i = 0; i < PL_MAX_VOICES; ++i) {
        atomic_init(&s->uiVoiceNote[i], -1);
        atomic_init(&s->uiVoiceState[i], PL_VOICE_IDLE);
        atomic_init(&s->uiVoiceFactor[i], 0.0f);
    }
    pl_inst_reset_ui_humanize_atomics(s);
    atomic_init(&s->uiHarmonyMask, 0);
    atomic_init(&s->uiHarmonyRoot, 0);
    for (i = 0; i < PL_MAX_VOICES; ++i)
        atomic_init(&s->uiHarmonyRole[i], PL_HROLE_NONE);
    pl_harmony_init(&s->harmonyState);
    memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
    s->harmonyHeld = 0;
    pl_chord_detect_init(&s->chordDetect);
    s->harmonyChordActive = 0;
    pl_inst_reset_harmony_prev(s);
    s->prevFixedStack = 0;
    s->prevHarmonyGlideActive = 0;
    s->prevPolyMidiActive = 0;
    atomic_init(&s->panicClearsChord, 0);
    atomic_init(&s->uiChordRootPc, -1);
    atomic_init(&s->uiChordBassPc, -1);
    atomic_init(&s->uiChordQuality, PL_CHORD_NONE);
    atomic_init(&s->uiChordHeld, 0);
    atomic_init(&s->uiBbHarmRms, 0.0f);
    atomic_init(&s->uiBbPercRms, 0.0f);
    atomic_init(&s->uiLpcBurstGain, 1.0f);
    atomic_init(&s->uiAgcGain, 1.0f);
    atomic_init(&s->uiTransientEnv, 0.0f);
    atomic_init(&s->uiModWheelIn, 0.0f);
    atomic_init(&s->uiPitchWheelIn, 0.0f);
    atomic_init(&s->uiAftertouchIn, 0.0f);
    atomic_init(&s->uiSustainIn, 0);
    atomic_init(&s->uiFreezeState, PL_FREEZE_STATE_LIVE);
    atomic_init(&s->uiFreezeLoopSec, 0.0f);
    atomic_init(&s->uiFreezePlayPos01, 0.0f);
    atomic_init(&s->uiFreezePlayPos2, -1.0f);
    atomic_init(&s->uiFreezeNormGain, 1.0f);
    atomic_init(&s->uiFreezeXfadeEffMs, 0.0f);
    atomic_init(&s->uiFreezeCapturedF0, 0.0f);
    atomic_init(&s->uiWaveSeq, 0u);
    for (i = 0; i < PL_FREEZE_WAVE_BINS; ++i) {
        atomic_init(&s->uiFreezeWaveMin[i], 0.0f);
        atomic_init(&s->uiFreezeWaveMax[i], 0.0f);
    }

    /* WP-33: Reconfig-Anforderungen. Startzustand: kein Wunsch offen,
     * aktiver Modus = FREE (Deskriptor-Default von pitchSource). */
    for (i = 0; i < (int)PL_RQ_COUNT; ++i) {
        /* -1 = noch kein gueltiger Wunsch. Wichtig fuer die Dedup-Logik in
         * pl_inst_req_set(): der erste Wunsch (auch 0/0, z. B. FFT 1024 + Osamp 4)
         * muss eine Sequenz erzeugen, sonst wuerde er nie angewendet. */
        atomic_init(&s->req[i].a, -1);
        atomic_init(&s->req[i].b, -1);
        atomic_init(&s->req[i].wishSeq, 0u);
        atomic_init(&s->req[i].appliedSeq, 0u);
        atomic_init(&s->req[i].activeA, 0);
        atomic_init(&s->req[i].activeB, 0);
        atomic_init(&s->req[i].applies, 0u);
    }
    atomic_init(&s->req[PL_RQ_MODE].activeA, PL_SRC_FREE);
    /* WP-45: Phase-Lock-Schalter startet auf dem Engine-Default (AN) und ist
     * damit sofort "aktiv" (kein Scheinwunsch beim Aufbau). */
    atomic_init(&s->req[PL_RQ_PHASE_LOCK].a,
                SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT);
    atomic_init(&s->req[PL_RQ_PHASE_LOCK].activeA,
                SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT);
    /* WP-60: Formant-Schalter startet auf dem Engine-Default (Ignore). */
    atomic_init(&s->req[PL_RQ_FORMANT].a,
                SPARTA_PITCH_SHIFT_FORMANT_DEFAULT);
    atomic_init(&s->req[PL_RQ_FORMANT].activeA,
                SPARTA_PITCH_SHIFT_FORMANT_DEFAULT);
    atomic_init(&s->serviceRuns, 0u);

    for (i = 0; i < (int)PL_EVENT_COUNT; ++i)
        atomic_init(&s->dropped[i], 0ull);

    s->routeDet2Prev = 0;
    s->routeReftPrev = 0;
    atomic_init(&s->det2Runs, 0ull);
    atomic_init(&s->reftRuns, 0ull);
    s->monoPolyPlayedNote = -1;
    pl_inst_clear_mpe_input_state(s);

    return s;
}

void pl_instance_destroy(PL_Instance** inst)
{
    PL_Instance* s;
    if (inst == NULL || *inst == NULL)
        return;
    s = *inst;

    pl_pitch_detect_destroy(&s->detector);
    pl_pitch_detect_destroy(&s->refDetector);
    pl_reference_track_destroy(&s->refTrack);
    pl_midi_out_destroy(&s->midiOut);
    pl_mpe_out_destroy(&s->mpeOut);
    pl_midi_delay_destroy(&s->midiDelay);
    if (s->polySwap != NULL)
        pl_poly_swap_destroy(&s->polySwap);
    if (s->freeze != NULL)
        pl_freeze_destroy(&s->freeze);

    free(s->monoScratch);
    free(s->refScratch);
    free(s->freezeScratch);
    free(s->liveDryScratch);
    free(s);

    *inst = NULL;
}

/* Scratch-Puffer vorallokieren (nur prepare). */
static int ensure_scratch(float** buf, int* cap, int n)
{
    if (*cap >= n)
        return 0;
    {
        float* p = (float*)realloc(*buf, (size_t)n * sizeof(float));
        if (p == NULL)
            return -1;
        memset(p, 0, (size_t)n * sizeof(float));
        *buf = p;
        *cap = n;
    }
    return 0;
}

/* Initialen Block (oder Deskriptor-Defaults) in die Bruecke spiegeln. Nur in
 * prepare() (kein Audio laeuft) darf s->block initialisiert werden. */
static void store_initial_prepare(PL_Instance* s, const PL_ParamBlock* initial)
{
    int i;
    if (initial != NULL) {
        for (i = 0; i < PL_PARAM_COUNT; ++i) {
            pl_inst_pset(s, (PL_ParamId)i, initial->value[i]);
            s->block.value[i] = initial->value[i];
        }
        s->block.generation = initial->generation;
    } else {
        for (i = 0; i < PL_PARAM_COUNT; ++i) {
            const PL_ParamDesc* d = pl_params_at(i);
            const float v = (d != NULL) ? (float)d->def : 0.0f;
            pl_inst_pset(s, (PL_ParamId)i, v);
            s->block.value[i] = v;
        }
    }
}

/* Resync/State-Load: schreibt AUSSCHLIESSLICH die atomaren param[]-Spiegel
 * und erhoeht resyncSeq (Release). s->block bleibt Audio-Thread-Eigentum. */
void pl_inst_store_resync_params(PL_Instance* s, const PL_ParamBlock* values)
{
    int i;
    if (values != NULL) {
        for (i = 0; i < PL_PARAM_COUNT; ++i)
            pl_inst_pset(s, (PL_ParamId)i, values->value[i]);
    } else {
        for (i = 0; i < PL_PARAM_COUNT; ++i) {
            const PL_ParamDesc* d = pl_params_at(i);
            const float v = (d != NULL) ? (float)d->def : 0.0f;
            pl_inst_pset(s, (PL_ParamId)i, v);
        }
    }
    atomic_fetch_add_explicit(&s->resyncSeq, 1u, memory_order_release);
}

int pl_instance_prepare(PL_Instance* s, double sampleRate, int maxBlock,
                        int nIn, int nOut, const PL_ParamBlock* initial)
{
    uint32_t uiSeq0;
    if (s == NULL)
        return -1;

    s->sampleRate = sampleRate;
    s->maxBlock   = maxBlock;
    s->nIn        = nIn;
    s->nOut       = nOut;
    s->layoutChannels = pl_inst_clamp(nIn, 1, PL_INSTANCE_MAX_CHANNELS);

    /* 1. RESYNC-Durchlauf: Konfiguration VOR der Engine-Allokation. */
    store_initial_prepare(s, initial);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_FFT_SIZE,        PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_OVERSAMPLING,    PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_PITCH_SOURCE,    PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_PITCH_SEMITONES, PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_GLIDE_MS,        PL_MODE_RESYNC);
    /* WP-92: Choir Tone und Portamento VOR dem ersten Engine-Build setzen,
     * damit die Start-Engine sie bereits erbt. */
    pl_inst_apply_parameter_from_params(s, PL_PARAM_CHOIR_BASS_DB,    PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_CHOIR_AIR_DB,     PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_PORTAMENTO_MODE,  PL_MODE_RESYNC);
    /* WP-95: Detektionsprofil und Pegelgate vor dem ersten Frame setzen. */
    pl_inst_apply_parameter_from_params(s, PL_PARAM_DETECTION_PROFILE, PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_LEVEL_GATE_DB,     PL_MODE_RESYNC);
    /* WP-96: Detector Sync VOR dem ersten Engine-Build (Latenz/Ring), Wet
     * Attack Swell als Live-Spiegel. WP-96b: Modus zuerst, damit der
     * Auto-/Manual-Zielwert beim Build bereits feststeht; danach Auto-Ziel
     * und Modusfreigabe aus den Parametern nachziehen. */
    pl_inst_apply_parameter_from_params(s, PL_PARAM_DETECTOR_SYNC_MODE,   PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_DETECTOR_SYNC_MS,     PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_WET_ATTACK_SWELL_MS,  PL_MODE_RESYNC);
    /* WP-97: Verfahren und getrennte Input-2-Konfiguration vor dem ersten
     * Frame setzen, danach das (Sidechain-bewusste) Auto-Ziel nachziehen. */
    pl_inst_apply_parameter_from_params(s, PL_PARAM_PITCH_DETECTOR,        PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_REF_PITCH_DETECTOR,    PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_REF_DETECTION_PROFILE, PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_REF_PITCH_MIN_HZ,      PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_REF_PITCH_MAX_HZ,      PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_REF_LEVEL_GATE_DB,     PL_MODE_RESYNC);
    pl_inst_sync_auto_target_from_params(s);
    pl_inst_sync_mode_activity_from_params(s);
    /* WP-48b: Motorwunsch vor dem ersten Build hinterlegen, damit die
     * Start-Engine bereits mit dem gewaehlten Motor gebaut wird. */
    pl_inst_apply_parameter_from_params(s, PL_PARAM_ENGINE_MOTOR,       PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_MULTIRES_SHORT_FFT, PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_MULTIRES_SPLIT_HZ,  PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_BEATBOX_BYPASS,     PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_FORMANT_MODEL,      PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_FORMANT_LOOKAHEAD,  PL_MODE_RESYNC);
    /* WP-98/WP-99c: Humanize-Block (inkl. Formant Spread und Attack
     * Retrigger) vor dem ersten Build. */
    pl_inst_apply_parameter_from_params(s, PL_PARAM_HUMANIZE_AMOUNT,        PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_HUMANIZE_TIMING_MS,     PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_HUMANIZE_DETUNE_CENTS,  PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_HUMANIZE_SCOOP,         PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_HUMANIZE_DYNAMICS,      PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_HUMANIZE_FORMANT_SPREAD,PL_MODE_RESYNC);
    pl_inst_apply_parameter_from_params(s, PL_PARAM_HUMANIZE_RETRIGGER_MS,  PL_MODE_RESYNC);
    /* WP-110b: Voice Character vor dem ersten Build spiegeln. */
    pl_inst_apply_parameter_from_params(s, PL_PARAM_VOICE_CHARACTER,        PL_MODE_RESYNC);
    /* WP-114: ADSR vor dem ersten Engine-Build an den Swap spiegeln. */
    pl_inst_apply_env_from_params(s);

    /* WP-33: Kanalzahl des Aufbaus als Anforderung hinterlegen und ALLE
     * Wuensche auf dem Control-Thread anwenden - so landet die Kanalzahl im
     * ersten Build und der Startzustand ist sofort aktiv (pending == 0). */
    pl_instance_request_channels(s, s->layoutChannels);
    pl_inst_apply_requests(s);

    if (s->detector != NULL)
        pl_pitch_detect_prepare(s->detector, sampleRate);
    if (s->refDetector != NULL)
        pl_pitch_detect_prepare(s->refDetector, sampleRate);
    if (s->refTrack != NULL)
        pl_reference_track_prepare(s->refTrack, sampleRate);

    if (ensure_scratch(&s->monoScratch, &s->monoScratchCap,
                       pl_inst_max(maxBlock, 1024)) != 0
        || ensure_scratch(&s->refScratch, &s->refScratchCap,
                          pl_inst_max(maxBlock, 1024)) != 0
        || ensure_scratch(&s->freezeScratch, &s->freezeScratchCap,
                          pl_inst_max(maxBlock, 1024)) != 0
        || ensure_scratch(&s->liveDryScratch, &s->liveDryScratchCap,
                          pl_inst_max(maxBlock, 1024)) != 0) {
        return -1;
    }
    if (s->freeze != NULL && pl_freeze_prepare(s->freeze, sampleRate) != 0)
        return -1;
    if (s->freeze != NULL)
        pl_freeze_reset(s->freeze);
    atomic_store_explicit(&s->freezeUiHold, 0, memory_order_relaxed);
    atomic_store_explicit(&s->freezeUiClear, 0, memory_order_relaxed);
    s->prevSustainMode = 0;
    s->freezePedalDown = 0;
    s->freezeCcDown = 0;
    s->freezeCcTracked = 0;
    s->freezeHoldAnyPrev = 0;
    s->prevFreezeState = PL_FREEZE_STATE_LIVE;
    s->freezeCapturedF0 = 0.0f;
    s->freezeLiveLastF0 = 0.0f;
    s->freezeLastDetF0 = 0.0f;
    s->freezeRecLogF0Sum = 0.0f;
    s->freezeRecLogF0Weight = 0.0f;
    s->freezeFollowDetSent = 0;
    s->midiEnvRms = 0.0f;

    if (s->midiOut != NULL) {
        pl_midi_out_request_panic(s->midiOut);
        pl_midi_out_reset(s->midiOut);
    }
    if (s->mpeOut != NULL) pl_mpe_out_reset(s->mpeOut);
    s->prevMidiOutMode = PL_MIDI_OUT_MODE_PITCH_DETECT;
    if (s->midiDelay != NULL)
        pl_midi_delay_clear(s->midiDelay);

    pl_inst_clear_poly_keys(s);
    pl_inst_clear_mpe_input_state(s);
    s->polySounding = 0;
    s->polySustainDown = 0;
    /* WP-46 Schritt 3/5: Haltenote wird beim ersten FREE-/REFERENCE-Block neu
     * gesetzt (dieselbe Mechanik, nur ein Modus gleichzeitig aktiv). */
    s->freeHeld = 0;
    s->freeHeldNote = -1;
    /* WP-81a: Harmonizer-Zustand gehoert zum Audio-Pfad und wird mit
     * zurueckgesetzt (keine alte Rastung in einen neuen Take). */
    pl_harmony_reset(&s->harmonyState);
    memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
    s->harmonyHeld = 0;
    /* WP-81f: Ein gehaltener MIDI-Akkord ueberlebt einen Host-
     * deactivate()/activate()-Zyklus (Latenzaenderung durch Motor- oder
     * Fensterwechsel). Nur bei Pitch Mode == MIDI Chord und Chord Hold = On;
     * All-Notes-Off, Chord Hold = Off und Moduswechsel loeschen ihn weiterhin
     * (letzteres ueber den harmonyChordActive-Vergleich im Audio-Block). */
    {
        const int keepChord =
            ((int)(pl_inst_pget(s, PL_PARAM_PITCH_SOURCE) + 0.5f)
             == PL_SRC_HARMONY_CHORD)
            && (pl_inst_pget(s, PL_PARAM_HARMONY_CHORD_HOLD) > 0.5f)
            && s->chordDetect.committed.valid
            && (s->chordDetect.committed.pcMask != 0);
        if (keepChord) {
            pl_chord_detect_reset_keep_held(&s->chordDetect, 1);
            s->harmonyChordActive = 1;
            atomic_store_explicit(&s->uiChordRootPc,
                                  s->chordDetect.committed.rootPc,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiChordBassPc,
                                  s->chordDetect.committed.bassPc,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiChordQuality,
                                  (int)s->chordDetect.committed.quality,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiChordHeld, 1, memory_order_relaxed);
        } else {
            pl_chord_detect_reset(&s->chordDetect);
            s->harmonyChordActive = 0;
            atomic_store_explicit(&s->uiChordRootPc, -1, memory_order_relaxed);
            atomic_store_explicit(&s->uiChordBassPc, -1, memory_order_relaxed);
            atomic_store_explicit(&s->uiChordQuality, PL_CHORD_NONE,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiChordHeld, 0, memory_order_relaxed);
        }
    }
    pl_inst_reset_harmony_prev(s);
    /* WP-46 Schritt 4 / WP-49: UI-Notenspiegel und Notenstapel des
     * MIDI_MONO-Polypfads. */
    s->monoPolyPlayedNote = -1;
    s->monoStackCount = 0;
    s->monoStackActivePrev = 0;
    s->prevFixedStack = 0;
    s->prevHarmonyGlideActive = 0;
    s->prevPolyMidiActive = 0;

    {
        memset(&s->frame, 0, sizeof(s->frame));
        s->frame.midiNote = -1;
        s->frame.playedNote = -1;
        s->blockCounter = 0;
        pl_bend_init(&s->bend, sampleRate);

        /* 2. RESYNC-Durchlauf: alle Live-Werte spiegeln. */
        pl_inst_apply_all_parameters(s, PL_MODE_RESYNC);

        if (s->polySwap != NULL) {
            s->polyChannels = s->layoutChannels;
            pl_poly_swap_prepare(s->polySwap, sampleRate, s->polyChannels,
                                 maxBlock, pl_inst_current_fft_size(s), pl_inst_current_osamp(s),
                                 (int)(pl_inst_pget(s, PL_PARAM_MAX_VOICES) + 0.5f));
            s->polyPrepared = 1;
        }

        /* 3. RESYNC-Durchlauf: poly_prepare setzt Engine-Setter zurueck. */
        pl_inst_apply_all_parameters(s, PL_MODE_RESYNC);
        /* Wuensche (maxVoices/Modus) auf die vorbereitete Poly-Engine anwenden. */
        pl_inst_apply_requests(s);
        /* WP-45: Schalter auf die FRISCH gebaute Poly-Engine anwenden, auch
         * wenn der Wunsch unveraendert (Default AN) ist. */
        pl_inst_apply_phase_lock(s, atomic_load_explicit(&s->req[PL_RQ_PHASE_LOCK].a,
                                                 memory_order_relaxed));
        /* WP-60: Formant-Betriebsart auf die frisch gebaute Poly-Engine. */
        pl_inst_apply_formant(s, atomic_load_explicit(&s->req[PL_RQ_FORMANT].a,
                                              memory_order_relaxed));

        /* Snap der Poly-Mischung: dryWet-Ziel und Gate sofort uebernehmen,
         * damit der Startzustand exakt der Konfiguration entspricht (kein
         * Einblenden eines alten Defaults). */
        if (s->polySwap != NULL && s->polyPrepared)
            pl_poly_swap_reset(s->polySwap);
    }

    s->absSample = 0;
    /* WP-118b: alle UI-Spiegel im selben Seqlock-Schnappschuss zuruecksetzen. */
    uiSeq0 = atomic_load_explicit(&s->uiSeq, memory_order_relaxed);
    atomic_store_explicit(&s->uiSeq, uiSeq0 + 1u, memory_order_relaxed);
    PL_FENCE_RELEASE();
    atomic_store_explicit(&s->uiMidiNote, -1, memory_order_relaxed);
    atomic_store_explicit(&s->uiBend14, 8192, memory_order_relaxed);
    atomic_store_explicit(&s->uiMidiOutActiveVoices, 0, memory_order_relaxed);
    atomic_store_explicit(&s->uiMidiOutClippedVoices, 0, memory_order_relaxed);
    atomic_store_explicit(&s->uiPlayedNote, -1, memory_order_relaxed);
    atomic_store_explicit(&s->uiEffectiveFactor, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiActiveVoices, 0, memory_order_relaxed);
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            atomic_store_explicit(&s->uiVoiceNote[v], -1, memory_order_relaxed);
            atomic_store_explicit(&s->uiVoiceState[v], PL_VOICE_IDLE,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiVoiceFactor[v], 0.0f,
                                  memory_order_relaxed);
        }
        pl_inst_reset_ui_humanize_atomics(s);
    }
    atomic_store_explicit(&s->uiBbHarmRms, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiBbPercRms, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiLpcBurstGain, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiAgcGain, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiTransientEnv, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiModWheelIn, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiPitchWheelIn, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiAftertouchIn, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiSustainIn, 0, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeState, PL_FREEZE_STATE_LIVE,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeLoopSec, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezePlayPos01, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezePlayPos2, -1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeNormGain, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeXfadeEffMs, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeCapturedF0, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiWaveSeq, 0u, memory_order_relaxed);
    {
        int wi;
        for (wi = 0; wi < PL_FREEZE_WAVE_BINS; ++wi) {
            atomic_store_explicit(&s->uiFreezeWaveMin[wi], 0.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiFreezeWaveMax[wi], 0.0f,
                                  memory_order_relaxed);
        }
    }
    PL_FENCE_RELEASE();
    atomic_store_explicit(&s->uiSeq, uiSeq0 + 2u, memory_order_relaxed);

    {
        (void)pl_inst_compute_latency(s);
        if (s->midiDelay != NULL)
            pl_midi_delay_set_delay(s->midiDelay, pl_inst_compute_midi_delay_samples(s));
    }

    atomic_store_explicit(&s->prepared, 1, memory_order_release);
    return 0;
}

void pl_instance_release(PL_Instance* s)
{
    if (s == NULL)
        return;
    if (s->midiOut != NULL)
        pl_midi_out_request_panic(s->midiOut);
    if (s->midiDelay != NULL)
        pl_midi_delay_clear(s->midiDelay);
}

/* WP-87a CLAP: native polyphonic-expression host capability (not a host
 * parameter; default 0 keeps all non-CLAP hosts bit-identical). */
void pl_instance_set_midi_out_poly_expr_16(PL_Instance* inst, int enable)
{
    if (inst == NULL || inst->mpeOut == NULL) return;
    pl_mpe_out_set_poly_expr_16(inst->mpeOut, enable);
}

int pl_instance_get_midi_out_poly_expr_16(const PL_Instance* inst)
{
    if (inst == NULL || inst->mpeOut == NULL) return 0;
    return pl_mpe_out_get_poly_expr_16(inst->mpeOut);
}

/* ------------------------------------------------------------------ */
/*                        Parameter-Eingang                           */
/* ------------------------------------------------------------------ */


void pl_instance_service(PL_Instance* s)
{
    int prevLat;
    int lat;
    if (s == NULL)
        return;

    /* 0. WP-33: vereinigte Anforderungen anwenden - je Kategorie hoechstens
     *    EINE Anwendung pro Aufruf, "letzter Wunsch gewinnt". Dies ist die
     *    EINZIGE Stelle, an der eine Strukturaenderung ausgefuehrt wird. */
    pl_inst_apply_requests(s);
    atomic_fetch_add_explicit(&s->serviceRuns, 1u, memory_order_relaxed);

    /* 1. Poly-GC (destroy der ausgemusterten Instanz) + Build-Schleife.
     *    collect_garbage baut hoechstens EINE neue Engine pro Aufruf. */
    if (s->polySwap != NULL)
        pl_poly_swap_collect_garbage(s->polySwap);

    /* 2. Latenz aus der AKTIVEN Konfiguration; MIDI-Delay angleichen. Der
     *    Dry-Tap der Poly-Engine folgt dem Swap selbst; ein separater Codec-/
     *    Mix-Abgleich entfaellt. Eine Panik wird nur bei geaenderter
     *    AUDIO-Latenz angefordert (Engine-/FFT-Wechsel); reine Detektor-/
     *    Profil-/Modus-Aenderungen remappen die Warteschlange in
     *    pl_midi_delay_apply_pending() ohne laufende Noten zu beenden. */
    prevLat = atomic_load_explicit(&s->uiLatency, memory_order_relaxed);
    lat = pl_inst_compute_latency(s);

    if (s->midiDelay != NULL) {
        const int midiDelaySmp = pl_inst_compute_midi_delay_samples(s);
        if (midiDelaySmp != pl_midi_delay_get_delay(s->midiDelay))
            pl_midi_delay_set_delay(s->midiDelay, midiDelaySmp);
        if (lat != prevLat && s->midiOut != NULL) pl_midi_out_request_panic(s->midiOut);
    }
}

int pl_instance_latency(const PL_Instance* s)
{
    if (s == NULL)
        return 0;
    if (!s->prepared)
        return atomic_load_explicit(&s->uiLatency, memory_order_relaxed);
    /* Latenz-Hoheit (WP-33): ausschliesslich aus der AKTIVEN Konfiguration.
     * Ein anstehender Wunsch aendert diesen Wert nicht. */
    return pl_inst_latency_from_active(s);
}

/* ------------------------------------------------------------------ */
/*        Reconfig-Zustand und Diagnose (WP-33)                       */
/* ------------------------------------------------------------------ */

int pl_instance_active_channels(const PL_Instance* s)
{
    if (s == NULL || !s->prepared)
        return 0;
    /* WP-46 Schritt 6: einziger Motor ist die Poly-Engine; ihre Aufbau-
     * Kanalzahl ist die aktive Kanalzahl. */
    return s->polyChannels;
}

int pl_instance_active_max_voices(const PL_Instance* s)
{
    if (s == NULL)
        return 0;
    return atomic_load_explicit(&s->req[PL_RQ_MAX_VOICES].activeA,
                                memory_order_relaxed);
}

int pl_instance_active_mode(const PL_Instance* s)
{
    if (s == NULL)
        return PL_SRC_FREE;
    return atomic_load_explicit(&s->req[PL_RQ_MODE].activeA,
                                memory_order_relaxed);
}

void pl_instance_route_plan(const PL_Instance* s, PL_RoutePlan* out)
{
    const int mode = (s != NULL) ? pl_instance_active_mode(s) : PL_SRC_FREE;
    pl_router_plan_for_source(mode, out);
}

int pl_instance_pending_engine(const PL_Instance* s)
{
    if (s == NULL || !s->prepared)
        return 0;
    if (pl_inst_req_pending(s, PL_RQ_ENGINE))
        return 1;
    /* WP-46 Schritt 6: nur die Swap-Engine kann einen Engine-Wunsch offen
     * halten; einen zweiten (Codec-)Pfad gibt es nicht mehr. */
    if (s->polySwap == NULL)
        return 0;
    if (pl_poly_swap_pending(s->polySwap))
        return 1;
    if (pl_poly_swap_active_fft(s->polySwap)
            != pl_poly_swap_desired_fft(s->polySwap))
        return 1;
    if (pl_poly_swap_active_osamp(s->polySwap)
            != pl_poly_swap_desired_osamp(s->polySwap))
        return 1;
    return 0;
}

int pl_instance_pending_channels(const PL_Instance* s)
{
    (void)s;
    /* WP-46: Alle Modi laufen ueber den Poly-Motor; ein Kanalwunsch bleibt
     * dort latent (kein Mono-Codec mehr, der umgebaut werden muesste). */
    return 0;
}

int pl_instance_pending_max_voices(const PL_Instance* s)
{
    int wish;
    if (s == NULL || !s->prepared)
        return 0;
    if (pl_inst_req_pending(s, PL_RQ_MAX_VOICES))
        return 1;
    wish = atomic_load_explicit(&s->req[PL_RQ_MAX_VOICES].a,
                                memory_order_relaxed);
    return (wish >= 1 && wish != pl_instance_active_max_voices(s)) ? 1 : 0;
}

int pl_instance_pending_mode(const PL_Instance* s)
{
    int wish;
    if (s == NULL || !s->prepared)
        return 0;
    if (pl_inst_req_pending(s, PL_RQ_MODE))
        return 1;
    wish = atomic_load_explicit(&s->req[PL_RQ_MODE].a, memory_order_relaxed);
    if (wish < 0)
        return 0;                       /* noch kein gueltiger Wunsch */
    return (wish != pl_instance_active_mode(s)) ? 1 : 0;
}

int pl_instance_reconfigure_pending(const PL_Instance* s)
{
    if (s == NULL)
        return 0;
    if (pl_instance_pending_engine(s))      return 1;
    if (pl_instance_pending_channels(s))    return 1;
    if (pl_instance_pending_max_voices(s))  return 1;
    if (pl_instance_pending_mode(s))        return 1;
    return 0;
}

void pl_instance_request_stats(const PL_Instance* s, PL_RequestStats* out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (s == NULL)
        return;
    out->serviceRuns    = atomic_load_explicit(&s->serviceRuns,
                                              memory_order_relaxed);
    out->engineApplies  = atomic_load_explicit(&s->req[PL_RQ_ENGINE].applies,
                                              memory_order_relaxed);
    out->channelApplies = atomic_load_explicit(&s->req[PL_RQ_CHANNELS].applies,
                                              memory_order_relaxed);
    out->voiceApplies   = atomic_load_explicit(&s->req[PL_RQ_MAX_VOICES].applies,
                                              memory_order_relaxed);
    out->modeApplies    = atomic_load_explicit(&s->req[PL_RQ_MODE].applies,
                                              memory_order_relaxed);
}

void pl_instance_analysis_stats(const PL_Instance* s,
                                PL_InstanceAnalysisStats* out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (s == NULL)
        return;
    out->det2Runs = atomic_load_explicit(&s->det2Runs, memory_order_relaxed);
    out->reftRuns = atomic_load_explicit(&s->reftRuns, memory_order_relaxed);
    if (s->polySwap != NULL) {
        PL_PolyVoiceCounters pc;
        pl_poly_swap_get_counters(s->polySwap, &pc);
        out->voicesProcessed   = pc.voicesProcessed;
        out->voicesSkippedIdle = pc.voicesSkippedIdle;
        out->voicePrimeBlocks  = pc.voicePrimeBlocks;
        out->voiceFrames       = pc.voiceFrames;
    }
}

int pl_instance_get_formant_diag(const PL_Instance* inst, float* srcK,
                                 float* nnK, int maxK, float* factorOut)
{
    if (inst == NULL || inst->polySwap == NULL)
        return 0;
    return pl_poly_swap_get_formant_diag(inst->polySwap, srcK, nnK, maxK,
                                         factorOut);
}

int pl_instance_get_formant_src_diag(const PL_Instance* inst, float* srcK,
                                     int maxK, float* factorOut,
                                     long long* timeOut, int* activeOut)
{
    if (inst == NULL || inst->polySwap == NULL) {
        if (factorOut != NULL) *factorOut = 1.0f;
        if (timeOut != NULL) *timeOut = 0;
        if (activeOut != NULL) *activeOut = 0;
        return 0;
    }
    return pl_poly_swap_get_formant_src_diag(inst->polySwap, srcK, maxK,
                                             factorOut, timeOut, activeOut);
}

int pl_instance_compute_formant_nn_diag(const PL_Instance* inst,
                                        const float* srcK, int nSrcK,
                                        float factor, long long lpcTime,
                                        int lpcActive, float* nnK, int maxNnK)
{
    if (inst == NULL || inst->polySwap == NULL)
        return 0;
    return pl_poly_swap_compute_formant_nn_diag(inst->polySwap, srcK, nSrcK,
                                                factor, lpcTime, lpcActive,
                                                nnK, maxNnK);
}

void pl_instance_get_ui(const PL_Instance* s, PL_UiState* out)
{
    int v;
    int attempt;
    if (s == NULL || out == NULL)
        return;

    /* WP-118b: begrenzte Seqlock-Wiederholung (max. 8 Versuche), damit die UI
     * einen konsistenten Schnappschuss aus Detektor-f0 und Stimmen-Faktoren
     * liest und nie unendlich lange haengen bleibt. Alle Nutzfelder sind
     * atomar (relaxed), die Ordnung liefern uiSeq + Fences. */
    for (attempt = 0; attempt < 8; ++attempt) {
        uint32_t s1 = atomic_load_explicit(&s->uiSeq, memory_order_acquire);
        uint32_t s2;
        if ((s1 & 1u) != 0u)
            continue;

        out->f0              = atomic_load_explicit(&s->uiF0, memory_order_relaxed);
        out->confidence      = atomic_load_explicit(&s->uiConfidence, memory_order_relaxed);
        out->cents           = atomic_load_explicit(&s->uiCents, memory_order_relaxed);
        out->note            = atomic_load_explicit(&s->uiDetectedNote, memory_order_relaxed);
        out->voiced          = atomic_load_explicit(&s->uiVoiced, memory_order_relaxed);
        out->refF0           = atomic_load_explicit(&s->uiRefF0, memory_order_relaxed);
        out->refCents        = atomic_load_explicit(&s->uiRefCents, memory_order_relaxed);
        out->refNote         = atomic_load_explicit(&s->uiRefNote, memory_order_relaxed);
        out->refActive       = atomic_load_explicit(&s->uiRefActive, memory_order_relaxed);
        out->refVoiced       = atomic_load_explicit(&s->uiRefVoiced, memory_order_relaxed);
        out->refValid        = atomic_load_explicit(&s->uiRefValid, memory_order_relaxed);
        out->refEver         = atomic_load_explicit(&s->uiRefEver, memory_order_relaxed);
        out->midiNote        = atomic_load_explicit(&s->uiMidiNote, memory_order_relaxed);
        out->bend14          = atomic_load_explicit(&s->uiBend14, memory_order_relaxed);
        out->midiOutActiveVoices =
            atomic_load_explicit(&s->uiMidiOutActiveVoices, memory_order_relaxed);
        out->midiOutClippedVoices =
            atomic_load_explicit(&s->uiMidiOutClippedVoices, memory_order_relaxed);
        out->midiInHeldVoices = atomic_load_explicit(&s->uiMidiInHeldVoices, memory_order_relaxed);
        out->voiceLimitOverflow =
            atomic_load_explicit(&s->uiVoiceLimitOverflow, memory_order_relaxed);
        out->mpeInZoneActive = atomic_load_explicit(&s->uiMpeInZoneActive, memory_order_relaxed);
        out->playedNote      = atomic_load_explicit(&s->uiPlayedNote, memory_order_relaxed);
        out->effectiveFactor = atomic_load_explicit(&s->uiEffectiveFactor, memory_order_relaxed);
        out->activeVoices    = atomic_load_explicit(&s->uiActiveVoices, memory_order_relaxed);
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            out->voiceNote[v]  = atomic_load_explicit(&s->uiVoiceNote[v], memory_order_relaxed);
            out->voiceState[v] = atomic_load_explicit(&s->uiVoiceState[v], memory_order_relaxed);
            out->voiceFactor[v] = atomic_load_explicit(&s->uiVoiceFactor[v], memory_order_relaxed);
        }
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            out->voiceHumCents[v] = atomic_load_explicit(
                &s->uiVoiceHumCents[v], memory_order_relaxed);
            out->voiceHumDelayMs[v] = atomic_load_explicit(
                &s->uiVoiceHumDelayMs[v], memory_order_relaxed);
            out->voiceHumFormantPct[v] = atomic_load_explicit(
                &s->uiVoiceHumFormantPct[v], memory_order_relaxed);
            out->voiceHumGain[v] = atomic_load_explicit(
                &s->uiVoiceHumGain[v], memory_order_relaxed);
        }
        out->bbHarmRms         = atomic_load_explicit(&s->uiBbHarmRms, memory_order_relaxed);
        out->bbPercRms         = atomic_load_explicit(&s->uiBbPercRms, memory_order_relaxed);
        out->lpcBurstGain      = atomic_load_explicit(&s->uiLpcBurstGain, memory_order_relaxed);
        out->agcGain           = atomic_load_explicit(&s->uiAgcGain, memory_order_relaxed);
        out->transientBypassEnv= atomic_load_explicit(&s->uiTransientEnv, memory_order_relaxed);
        out->modWheelIn        = atomic_load_explicit(&s->uiModWheelIn, memory_order_relaxed);
        out->pitchWheelIn      = atomic_load_explicit(&s->uiPitchWheelIn, memory_order_relaxed);
        out->aftertouchIn      = atomic_load_explicit(&s->uiAftertouchIn, memory_order_relaxed);
        out->sustainIn         = atomic_load_explicit(&s->uiSustainIn, memory_order_relaxed);
        out->harmonyMask       = (uint16_t)atomic_load_explicit(
                                     &s->uiHarmonyMask, memory_order_relaxed);
        out->harmonyRoot       = (uint8_t)atomic_load_explicit(
                                     &s->uiHarmonyRoot, memory_order_relaxed);
        for (v = 0; v < PL_MAX_VOICES; ++v)
            out->harmonyRole[v] = (uint8_t)atomic_load_explicit(
                                     &s->uiHarmonyRole[v], memory_order_relaxed);
        out->chordRootPc       = atomic_load_explicit(&s->uiChordRootPc,
                                                      memory_order_relaxed);
        out->chordBassPc       = atomic_load_explicit(&s->uiChordBassPc,
                                                      memory_order_relaxed);
        out->chordQuality      = atomic_load_explicit(&s->uiChordQuality,
                                                      memory_order_relaxed);
        out->chordHeld         = atomic_load_explicit(&s->uiChordHeld,
                                                      memory_order_relaxed);
        out->freezeState       = atomic_load_explicit(&s->uiFreezeState,
                                                      memory_order_relaxed);
        out->freezeLoopSec     = atomic_load_explicit(&s->uiFreezeLoopSec,
                                                      memory_order_relaxed);
        out->freezePlayPos01   = atomic_load_explicit(&s->uiFreezePlayPos01,
                                                      memory_order_relaxed);
        out->freezePlayPos2    = atomic_load_explicit(&s->uiFreezePlayPos2,
                                                      memory_order_relaxed);
        out->freezeNormGain    = atomic_load_explicit(&s->uiFreezeNormGain,
                                                      memory_order_relaxed);
        out->freezeXfadeEffMs  = atomic_load_explicit(&s->uiFreezeXfadeEffMs,
                                                      memory_order_relaxed);
        out->freezeCapturedF0  = atomic_load_explicit(&s->uiFreezeCapturedF0,
                                                      memory_order_relaxed);

        PL_FENCE_ACQUIRE();
        s2 = atomic_load_explicit(&s->uiSeq, memory_order_acquire);
        if (s1 == s2)
            break;
    }
    {
        int wi, waveAttempt;
        for (wi = 0; wi < PL_FREEZE_WAVE_BINS; ++wi) {
            out->freezeWaveMin[wi] = 0.0f;
            out->freezeWaveMax[wi] = 0.0f;
        }
        for (waveAttempt = 0; waveAttempt < 8; ++waveAttempt) {
            uint32_t seq1 = atomic_load_explicit(&s->uiWaveSeq,
                                                 memory_order_acquire);
            uint32_t seq2;
            if ((seq1 & 1u) != 0u)
                continue;
            for (wi = 0; wi < PL_FREEZE_WAVE_BINS; ++wi) {
                out->freezeWaveMin[wi] = atomic_load_explicit(
                    &s->uiFreezeWaveMin[wi], memory_order_relaxed);
                out->freezeWaveMax[wi] = atomic_load_explicit(
                    &s->uiFreezeWaveMax[wi], memory_order_relaxed);
            }
            PL_FENCE_ACQUIRE();
            seq2 = atomic_load_explicit(&s->uiWaveSeq,
                                        memory_order_acquire);
            if (seq1 == seq2)
                break;
        }
    }
}

int pl_instance_state_get(const PL_Instance* s, PL_InstanceState* out)
{
    int i;
    int activeFft = 0, activeOs = 0;

    if (s == NULL || out == NULL)
        return -1;

    for (i = 0; i < PL_PARAM_COUNT; ++i)
        out->param[i] = atomic_load_explicit(&s->param[i], memory_order_relaxed);
    /* WP-33: der AKTIVE Modus (nicht der Wunsch) - Grundlage der Latenz. */
    out->source = pl_instance_active_mode(s);

    if (s->prepared && s->polySwap != NULL) {
        /* AKTIVE Konfiguration ist ausschliesslich die aktivierte
         * Swap-Engine (WP-46 Schritt 6: kein Codec-Zweig mehr). */
        activeFft = pl_poly_swap_active_fft(s->polySwap);
        activeOs  = pl_poly_swap_active_osamp(s->polySwap);
    }

    out->activeFft = activeFft;
    out->activeOsamp = activeOs;
    out->latencySamples = atomic_load_explicit(&s->uiLatency, memory_order_relaxed);
    /* Ein Wunsch gilt erst als erledigt, wenn er AKTIV ist (Wunsch-Sequenz
     * uebernommen UND aktiv != Ziel, z. B. waehrend Priming/Fade). */
    out->reconfigurePending = pl_instance_reconfigure_pending(s);
    out->polyPrepared = s->polyPrepared;
    out->polyBuildCount = (s->polySwap != NULL)
        ? (int)pl_poly_swap_build_count(s->polySwap) : 0;
    /* WP-34: kumulative Verlustzaehler je Event-Kategorie. */
    for (i = 0; i < (int)PL_EVENT_COUNT; ++i)
        out->droppedEvents[i] = pl_instance_dropped_events(s, (PL_EventKind)i);
    return 0;
}

unsigned long long pl_instance_dropped_events(const PL_Instance* s,
                                              PL_EventKind kind)
{
    unsigned long long v;
    if (s == NULL || (int)kind < 0 || (int)kind >= (int)PL_EVENT_COUNT)
        return 0ull;
    v = atomic_load_explicit(&s->dropped[kind], memory_order_relaxed);
    /* WP-34: Die Delay-Kategorie summiert zusaetzlich die im Ring
     * verdraengten Events (eigener Zaehler im Delay-Modul). */
    if (kind == PL_EVENT_DELAY && s->midiDelay != NULL)
        v += (unsigned long long)pl_midi_delay_dropped_events(s->midiDelay);
    return v;
}

void pl_instance_note_midi_in_dropped(PL_Instance* s,
                                      unsigned long long count)
{
    if (s == NULL || count == 0ull)
        return;
    atomic_fetch_add_explicit(&s->dropped[PL_EVENT_MIDI_IN], count,
                              memory_order_relaxed);
}

