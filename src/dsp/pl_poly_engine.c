/*
 * PitchLab - Poly-Engine: lifecycle, latency formulas, note events & diagnostics
 * (WP-121 Stage 2 split from monolithic pl_poly_engine.c).
 */

#include "pl_poly_engine_internal.h"

/* ------------------------------------------------------------------------- */
/*                                Helfer                                     */
/* ------------------------------------------------------------------------- */

int pl_poly_engine_effective_fft_size(int baseFftSize, double sampleRate)
{
    const double sr = (sampleRate > 0.0) ? sampleRate : 48000.0;
    int fft = (baseFftSize > 0) ? baseFftSize : PL_POLY_FFT_SIZE;
    int mult = 1;
    if (sr > 128000.0)
        mult = 4;
    else if (sr > 64000.0)
        mult = 2;
    fft *= mult;
    if (fft < 512) fft = 512;
    if (fft > 16384) fft = 16384;
    return fft;
}

/* Audit E / P1.8b: EINE Nominal-Latenzformel fuer Engine UND DpfPresets.
 * Die Motor-Verzoegerung ist die reine Motorlatenz (ohne Frame-FIFO). */
int pl_pe_nominal_motor_delay(int motor, int fftSize, int psyncWindowMs,
                                    double sampleRate)
{
    const double sr = (sampleRate > 0.0) ? sampleRate : 48000.0;
    const int effFft = pl_poly_engine_effective_fft_size(fftSize, sr);
    if (motor == PL_VOICE_MOTOR_PSOLA)
        return pl_psola_nominal_latency(sr);
    if (motor == PL_VOICE_MOTOR_PSYNC)
        return pl_psync_nominal_latency(psyncWindowMs, sr);
    if (motor == PL_VOICE_MOTOR_WSOLA)
        return pl_wsola_nominal_latency(sr);
    if (motor == PL_VOICE_MOTOR_MULTIRES) return pl_multires_nominal_latency(effFft);
    return effFft;
}

int pl_pe_nominal_base_latency(int motor, int fftSize, int psyncWindowMs,
                                     double sampleRate, int beatboxEnabled,
                                     int lpcLookSamples)
{
    const double sr = (sampleRate > 0.0) ? sampleRate : 48000.0;
    int base;
    const int motorDelay =
        pl_pe_nominal_motor_delay(motor, fftSize, psyncWindowMs, sr);

    if (motor == PL_VOICE_MOTOR_PSOLA
        || motor == PL_VOICE_MOTOR_PSYNC
        || motor == PL_VOICE_MOTOR_WSOLA
        || motor == PL_VOICE_MOTOR_MULTIRES) {
        base = PL_POLY_FRAME_SIZE + motorDelay;
    } else {
        base = pl_latency_samples(motorDelay);
    }
    if (beatboxEnabled != 0)
        base += pl_beatbox_sep_nominal_latency(sr);
    /* WP-111: einzige Quelle fuer die Lookahead-Zusatzlatenz (+6,7 ms). */
    if (lpcLookSamples > 0)
        base += lpcLookSamples;
    return base;
}

/* WP-96 Teil A/B: zusaetzliche Verzoegerung, damit die Motorlatenz die
 * gewaehlte Ziel-Latenz erreicht. Im Modus OFF sowie in Modi ohne
 * Tonhoehenabhaengigkeit (Free, Fixed Stack; MIDI + Fixed Root setzt der
 * Aufrufer ueber syncActive = 0) ist sie exakt 0. Nie negativ, gedeckelt
 * durch PL_MIX_MAX_LATENCY und den vorallokierten syncRing. */
int pl_pe_nominal_sync_delay(int base, double sampleRate,
                                   int detectorSyncMode, int syncActive,
                                   float effMs, int syncRingLen)
{
    int target, extra, maxExtra;
    if (!(sampleRate > 0.0))
        return 0;
    if (detectorSyncMode == PL_POLY_SYNC_OFF)
        return 0;
    if (!syncActive)
        return 0; /* 0 ms in Free / Fixed Root! */
    if (!(effMs > 0.5f))
        return 0;
    target = (int)llround((double)effMs * 0.001 * sampleRate);
    if (target <= base)
        return 0;
    extra = target - base;
    maxExtra = PL_MIX_MAX_LATENCY - base;
    if (maxExtra < 0)
        maxExtra = 0;
    if (extra > maxExtra)
        extra = maxExtra;
    if (syncRingLen > 0 && extra >= syncRingLen)
        extra = syncRingLen - 1;
    return extra;
}

/* WP-96: naechste Zweierpotenz >= v (mindestens 256). */
static int poly_next_pow2(int v)
{
    int p = 256;
    while (p < v)
        p <<= 1;
    return p;
}

/* Gemeldete Gruppenlaufzeit des Wet-Pfads (Wrapper um die Nominalformel). */
int pl_pe_motor_delay(const PL_PolyEngine* eng)
{
    if (eng == NULL)
        return PL_POLY_FFT_SIZE;
    return pl_pe_nominal_motor_delay(eng->motor, eng->fftSize,
                                    eng->psyncWindowMs, eng->sampleRate);
}

/* Grundlatenz des Motors ohne Detector-Sync-Lookahead. */
int pl_pe_base_latency(const PL_PolyEngine* eng)
{
    if (eng == NULL)
        return pl_pe_nominal_base_latency(PL_VOICE_MOTOR_VOCODER,
                                         PL_POLY_FFT_SIZE, 40, 0.0, 0, 0);
    return pl_pe_nominal_base_latency(
        eng->motor, eng->fftSize, eng->psyncWindowMs, eng->sampleRate,
        (eng->beatboxBypass != 0) ? 1 : 0, eng->lpcLookSamples);
}

/* WP-96 Teil A/B: zusaetzliche Verzoegerung aus dem Motor-Zustand. */
int pl_pe_sync_delay_samples(const PL_PolyEngine* eng)
{
    float effMs;
    if (eng == NULL || !(eng->sampleRate > 0.0))
        return 0;
    if (eng->detectorSyncMode == PL_POLY_SYNC_AUTO)
        effMs = eng->detectorSyncAutoMs;
    else
        effMs = eng->detectorSyncMs;
    return pl_pe_nominal_sync_delay(pl_pe_base_latency(eng), eng->sampleRate,
                                   eng->detectorSyncMode,
                                   eng->syncActiveForMode, effMs,
                                   eng->syncRingLen);
}

/* Einzige Latenzquelle der Engine: Grundlatenz + Sync-Lookahead. */
int pl_pe_latency(const PL_PolyEngine* eng)
{
    return pl_pe_base_latency(eng) + pl_pe_sync_delay_samples(eng);
}

/* ------------------------------------------------------------------------- */
/*                              Lifecycle                                    */
/* ------------------------------------------------------------------------- */

PL_PolyEngine* pl_poly_engine_create(void)
{
    PL_PolyEngine* eng = (PL_PolyEngine*)calloc(1, sizeof(PL_PolyEngine));

    if (eng == NULL)
        return NULL;

    eng->pool = pl_voice_pool_create();
    if (eng->pool == NULL) {
        free(eng);
        return NULL;
    }

    eng->mix = pl_mix_create();
    if (eng->mix == NULL) {
        pl_voice_pool_destroy(&eng->pool);
        free(eng);
        return NULL;
    }

    eng->humanize = pl_humanize_create();
    if (eng->humanize == NULL) {
        pl_mix_destroy(&eng->mix);
        pl_voice_pool_destroy(&eng->pool);
        free(eng);
        return NULL;
    }

    eng->tb = pl_transient_bypass_create(48000.0, PL_POLY_FRAME_SIZE);
    if (eng->tb == NULL) {
        pl_humanize_destroy(&eng->humanize);
        pl_mix_destroy(&eng->mix);
        pl_voice_pool_destroy(&eng->pool);
        free(eng);
        return NULL;
    }
    PL_ATOMIC_STORE_RLX(&eng->tbEnabled, 1);

    eng->sampleRate = 48000.0;
    eng->nChannels = 1;
    eng->prepared = 0;
    /* Nur Fallback fuer den nicht initialisierten Zustand: der Produktivpfad
     * setzt FFT/Oversampling ueber pl_poly_engine_set_fft_size() aus den
     * Parametern (WP-26/S5b); PL_POLY_FFT_SIZE/OSAMP sind kein fester Wert. */
    eng->fftSize = PL_POLY_FFT_SIZE;
    eng->osamp = PL_POLY_OSAMP;
    eng->psyncWindowMs = 40;
    eng->multiResShortFft = PL_MULTIRES_SHORT_AUTO;
    /* WP-96: Detector Sync aus (0 ms = exakter Bypass); Ring erst in prepare.
     * WP-96b: Direkt genutzte Engines (Tests) sind standardmaessig fuer den
     * Modus freigegeben; PL_Instance/PL_PolySwap setzen den Wert explizit. */
    eng->detectorSyncMs = 0.0f;
    eng->detectorSyncMode = PL_POLY_SYNC_OFF;
    eng->detectorSyncAutoMs = 0.0f;
    eng->syncActiveForMode = 1;
    eng->syncDelaySamples = 0;
    eng->syncRing = NULL;
    eng->syncRingLen = 0;
    eng->syncRingMask = 0;
    eng->syncWritePos = 0;
    PL_ATOMIC_STORE_RLX(&eng->wetAttackSwellMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->detectorDriven, 0);
    eng->swellPos = 1.0;
    eng->swellInFast = 0.0;
    eng->swellInSlow = 0.0;
    eng->swellFastCoef = 0.0;
    eng->swellSlowCoef = 0.0;
    eng->swellPluckLeft = 0;
    eng->swellFlushLeft = 0;
    eng->swellPrevVoiced = 0;
    eng->swellGotOnset = 0;
    PL_ATOMIC_STORE_RLX(&eng->multiResSplitHz, PL_MULTIRES_DEFAULT_SPLIT_HZ);
    PL_ATOMIC_STORE_RLX(&eng->mixMode, PL_MIX_SUM_1_OVER_N);
    PL_ATOMIC_STORE_RLX(&eng->dryWet, 1.0f);
    PL_ATOMIC_STORE_RLX(&eng->spread, 0.0f);
    eng->harmonyPanActive = 0;
    PL_ATOMIC_STORE_RLX(&eng->unisonMode, PL_UNISON_OFF);
    PL_ATOMIC_STORE_RLX(&eng->unisonMonoMode, 0);
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            eng->harmonyPan[v] = 0.0f;
            eng->humPrevHarmonyNote[v] = -1;
            eng->humPrevHarmonyActive[v] = 0;
        }
    }
    /* WP-82/WP-99c: Defaults exakt aus dem Parameter-Deskriptor (amount = 0
     * haelt den Audio-Pfad bit-identisch; Retrigger 0 ms = Off). */
    PL_ATOMIC_STORE_RLX(&eng->humAmount, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->humTimingMs, 12.0f);
    PL_ATOMIC_STORE_RLX(&eng->humDetuneCents, 10.0f);
    PL_ATOMIC_STORE_RLX(&eng->humScoop, 0.35f);
    PL_ATOMIC_STORE_RLX(&eng->humDynamics, 0.30f);
    PL_ATOMIC_STORE_RLX(&eng->humFormantSpreadPct, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->humRetriggerMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->humVoiceCharPct, 0.0f);
    eng->humUnvoicedMs = 0.0f;
    eng->humWasVoiced = 0;
    PL_ATOMIC_STORE_RLX(&eng->refMode, PL_POLY_REF_SNAP_TO_NOTE);
    PL_ATOMIC_STORE_RLX(&eng->pitchSnapPct, 100.0f);
    PL_ATOMIC_STORE_RLX(&eng->pitchPullSec, 0.0f);
    eng->snapRefMidi = -1;
    eng->snapRefInit = 0;
    eng->snapCandMidi = -1;
    eng->snapCandHoldMs = 0.0f;
    eng->snapUnvoicedMs = 0.0f;
    eng->snapOnsetPending = 0;
    eng->snapSlowDrift = 0.0;
    eng->snapKeptDev = 0.0;
    PL_ATOMIC_STORE_RLX(&eng->uiBbHarmRms, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiBbPercRms, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiAgcGain, 1.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiTbEnvPeak, 0.0f);
    eng->a4 = 440.0f;
    eng->fixedReferenceNote = 69;   /* A4 */
    eng->wsolaResyncSamples = PL_POLY_WSOLA_RESYNC_SAMPLES;
    eng->wsolaResyncMatchFrames = PL_POLY_WSOLA_RESYNC_MATCH_FRAMES;
    eng->detF0 = 0.0f;
    eng->prevDetF0 = 0.0f;          /* WP-100b */
    eng->detVoiced = 0;
    eng->heldDetF0 = 0.0f;
    eng->heldDetValid = 0;
    eng->detOctPend = 0;
    eng->unvoicedRun = 0;
    eng->attackSnap = 0;
    eng->periodSnap = 0;
    eng->glideMs = 80.0f;
    eng->phaseLock = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT;
    eng->formantMode = SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    eng->formantModel = 0;
    eng->formantShift = 1.0;
    eng->formantMix   = 1.0;
    eng->lpcOrder     = PL_LPC_ORDER;
    PL_ATOMIC_STORE_RLX(&eng->pitchOffsetSemis, 0.0f);
    /* WP-92: Defaults = Bypass (0 dB) und Portamento Off. */
    PL_ATOMIC_STORE_RLX(&eng->choirBassDb, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->choirAirDb, 0.0f);
    eng->portamentoMode = PL_PORTAMENTO_OFF;
    PL_ATOMIC_STORE_RLX(&eng->velocityDepth, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->modDepthCents, 50.0f);
    PL_ATOMIC_STORE_RLX(&eng->aftertouchMode, PL_AFTERTOUCH_OFF);
    PL_ATOMIC_STORE_RLX(&eng->modWheelTarget, 0.0f);
    eng->modWheelCur = 0.0f;
    PL_ATOMIC_STORE_RLX(&eng->envAttackMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->envDecayMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->envSustainPct, 100.0f);
    PL_ATOMIC_STORE_RLX(&eng->envReleaseMs, 20.0f);
    PL_ATOMIC_STORE_RLX(&eng->harmonyEnvEnabled, 0);
    eng->dryOverride = NULL;
    eng->dryOverrideLen = 0;
    eng->tbDryRmsSq = 0.0f;
    eng->tbWetRmsSq = 0.0f;
    eng->tbGainCur  = 1.0f;
    eng->tbRmsCoef  = 0.0f;
    eng->tbGainCoef = 0.0f;
    eng->tbRmsPrimed = 0;
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            eng->frameFactor[v] = 1.0f;
            eng->wsolaMatchFrames[v] = 0;
            eng->wsolaResyncLeader[v] = -1;
            eng->wsolaResyncPos[v] = 0;
            eng->wsolaLeaderValid[v] = 0;
            memset(eng->wsolaLeaderBuf[v], 0,
                   sizeof(eng->wsolaLeaderBuf[v]));
        }
    }
    pl_pe_reset_vibrato_lfo(eng);
    /* WP-46 Schritt 2: neutral = Gate weiterhin aus den Stimmen ableiten. */
    PL_ATOMIC_STORE_RLX(&eng->gateOverride, PL_POLY_GATE_NEUTRAL);
    PL_ATOMIC_STORE_RLX(&eng->ctrProcessed, 0ull);
    PL_ATOMIC_STORE_RLX(&eng->ctrSkipped, 0ull);
    PL_ATOMIC_STORE_RLX(&eng->ctrPrimeBlocks, 0ull);
    PL_ATOMIC_STORE_RLX(&eng->ctrFrames, 0ull);
    eng->agcGain = 1.0f;
    /* Default wie bisher: 100 % Wet. PL_Mix startet intern bei 0 %; der
     * Engine-Default setzt das Ziel (Snap erfolgt beim ersten reset). */
    pl_mix_set_dry_wet(eng->mix, 1.0f);
    return eng;
}

void pl_poly_engine_destroy(PL_PolyEngine** eng)
{
    if (eng == NULL || *eng == NULL)
        return;
    if ((*eng)->pool != NULL)
        pl_voice_pool_destroy(&(*eng)->pool);
    if ((*eng)->mix != NULL)
        pl_mix_destroy(&(*eng)->mix);
    if ((*eng)->humanize != NULL)
        pl_humanize_destroy(&(*eng)->humanize);
    if ((*eng)->tb != NULL)
        pl_transient_bypass_destroy(&(*eng)->tb);
    if ((*eng)->bbSep != NULL)
        pl_beatbox_sep_destroy(&(*eng)->bbSep);
    free((*eng)->bbPercRing);
    free((*eng)->syncRing);
    free((*eng)->lpcLookRing);
    free(*eng);
    *eng = NULL;
}

void pl_poly_engine_prepare(PL_PolyEngine* eng, double sampleRate,
                            int nChannels, int maxBlock)
{
    if (eng == NULL)
        return;

    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_MAX_CHANNELS) nChannels = PL_MAX_CHANNELS;
    eng->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    eng->nChannels = nChannels;
    eng->prevFramePeak = 0.0f;
    /* Audit D6: WSOLA-Resync-Zeiten mit der Samplerate skalieren
     * (48 kHz -> exakt 512 Samples / 15 Frames). */
    eng->wsolaResyncSamples = (int)llround(
        (double)PL_POLY_WSOLA_RESYNC_SAMPLES
        * (eng->sampleRate / 48000.0));
    if (eng->wsolaResyncSamples < 64)
        eng->wsolaResyncSamples = 64;
    eng->wsolaResyncMatchFrames = (int)llround(
        (double)PL_POLY_WSOLA_RESYNC_MATCH_FRAMES
        * (eng->sampleRate / 48000.0));
    if (eng->wsolaResyncMatchFrames < 1)
        eng->wsolaResyncMatchFrames = 1;

    /* AGC-Koeffizienten: 20 ms Aktivitaets-Gate, 80 ms RMS-Folger, 150 ms Gain. */
    eng->agcFastCoef = (float)(1.0 - exp(-1.0 / (0.020 * eng->sampleRate)));
    eng->agcRmsCoef  = (float)(1.0 - exp(-1.0 / (0.080 * eng->sampleRate)));
    eng->agcCoef     = (float)(1.0 - exp(-1.0 / (0.150 * eng->sampleRate)));
    /* WP-112: Transient-Bypass-Pegelnachfuehrung (60 ms RMS / 30 ms Gain). */
    eng->tbRmsCoef  = (float)(1.0 - exp(-1.0 / (0.060 * eng->sampleRate)));
    eng->tbGainCoef = (float)(1.0 - exp(-1.0 / (0.030 * eng->sampleRate)));
    eng->tbDryRmsSq  = 0.0f;
    eng->tbWetRmsSq  = 0.0f;
    eng->tbGainCur   = 1.0f;
    eng->tbRmsPrimed = 0;

    /* WP-96 Teil A: syncRing EINMAL vorallokieren (Allokation nur hier).
     * Laenge = naechste Zweierpotenz >= ceil(80 ms * sr) + Reserve. Damit ist
     * die maximal moegliche Zusatzverzoegerung immer im Ring abbildbar. */
    if (eng->syncRing != NULL) {
        free(eng->syncRing);
        eng->syncRing = NULL;
    }
    {
        const int need = (int)ceil((double)PL_POLY_SYNC_MAX_MS * 0.001
                                   * eng->sampleRate) + 16;
        const int len = poly_next_pow2(need);
        eng->syncRing = (float*)calloc((size_t)len, sizeof(float));
        if (eng->syncRing != NULL) {
            eng->syncRingLen = len;
            eng->syncRingMask = len - 1;
        } else {
            eng->syncRingLen = 0;
            eng->syncRingMask = 0;
        }
    }
    /* WP-111: Lookahead-Ring nur auf den vier LPC-Motoren allokieren.
     * Reihenfolge VOR syncDelaySamples/Mix, damit pl_pe_base_latency() die
     * Lookahead-Zusatzlatenz bereits enthaelt. */
    if (eng->lpcLookRing != NULL) {
        free(eng->lpcLookRing);
        eng->lpcLookRing = NULL;
    }
    eng->lpcLookSamples = (eng->formantLookahead != 0
                           && eng->motor != PL_VOICE_MOTOR_VOCODER)
        ? pl_lpc_lookahead_samples(eng->sampleRate) : 0;
    if (eng->lpcLookSamples > 0) {
        eng->lpcLookRing = (float*)calloc((size_t)PL_POLY_LPC_LOOK_RING,
                                          sizeof(float));
        if (eng->lpcLookRing == NULL)
            eng->lpcLookSamples = 0;
    }
    eng->lpcLookPos = 0;
    eng->syncWritePos = 0;
    eng->syncDelaySamples = pl_pe_sync_delay_samples(eng);

    /* WP-96 Teil B: Huellkurven-Koeffizienten (5 ms schnell / 50 ms langsam)
     * fuer die Pluck-Erkennung; Zustand startet offen (1.0). */
    eng->swellFastCoef = 1.0 - exp(-1.0 / (0.005 * eng->sampleRate));
    eng->swellSlowCoef = 1.0 - exp(-1.0 / (0.050 * eng->sampleRate));
    eng->swellPos = 1.0;
    eng->swellInFast = 0.0;
    eng->swellInSlow = 0.0;
    eng->swellPluckLeft = 0;
    eng->swellFlushLeft = 0;
    eng->swellPrevVoiced = 0;
    eng->swellGotOnset = 0;

    /* Dry/Wet-Mischung (Dry-Ring, Wet-Gate, Limiter) auf die TATSAECHLICHE
       Wet-Gruppenlaufzeit (= gemeldete Latenz der konfigurierten FFT) auslegen.
       Die Latenz kommt ausschliesslich aus pl_latency_samples(); Allokation
       findet nur hier (Message-Thread) statt. */
    if (eng->mix != NULL)
        pl_mix_prepare(eng->mix, eng->sampleRate, nChannels, maxBlock,
                       pl_pe_latency(eng));
    if (eng->mix != NULL)
        pl_mix_set_dry_wet(eng->mix, PL_ATOMIC_LOAD_RLX(&eng->dryWet));
    /* WP-92: Choir-Tone-Ziele erben (0 dB = exakter Bypass). */
    if (eng->mix != NULL) {
        pl_mix_set_choir_bass_db(eng->mix,
                                 PL_ATOMIC_LOAD_RLX(&eng->choirBassDb));
        pl_mix_set_choir_air_db(eng->mix,
                                PL_ATOMIC_LOAD_RLX(&eng->choirAirDb));
    }
    if (eng->tb != NULL) {
        pl_transient_bypass_prepare(eng->tb, eng->sampleRate,
                                    PL_POLY_FRAME_SIZE);
        pl_transient_bypass_set_enabled(eng->tb,
                                        PL_ATOMIC_LOAD_RLX(&eng->tbEnabled));
    }

    /* Paket G/H: Beatbox-Separator nur vorallokieren, wenn beatboxBypass
     * (Modus) != 0. Bei 0: 0 Speicher, 0 CPU, 0 ms Extra-Latenz. Modus 1
     * (Nativ) und 2..M (NN) teilen sich denselben Puffer; der Wechsel ist
     * nur ein Index/Zeiger im Separator. */
    if (eng->bbSep != NULL)
        pl_beatbox_sep_destroy(&eng->bbSep);
    if (eng->beatboxBypass != 0) {
        int maxDelay, size;
        eng->bbSep = pl_beatbox_sep_create(eng->sampleRate, PL_POLY_FRAME_SIZE);
        if (eng->bbSep != NULL)
            pl_beatbox_sep_set_mode(eng->bbSep, eng->beatboxBypass);
        maxDelay = pl_pe_motor_delay(eng) + eng->lpcLookSamples
                 + PL_POLY_FRAME_SIZE + 64;
        if (maxDelay < PL_BB_PERC_RING_MIN)
            maxDelay = PL_BB_PERC_RING_MIN;
        size = poly_next_pow2(maxDelay);
        if (eng->bbPercRing == NULL || size > eng->bbPercRingSize) {
            float* nr = (float*)calloc((size_t)size, sizeof(float));
            if (nr != NULL) {
                free(eng->bbPercRing);
                eng->bbPercRing = nr;
                eng->bbPercRingSize = size;
                eng->bbPercRingMask = size - 1;
            }
        }
    } else {
        free(eng->bbPercRing);
        eng->bbPercRing = NULL;
        eng->bbPercRingSize = 0;
        eng->bbPercRingMask = 0;
    }

    /* Engines vorallokieren (Nicht-Audio-Thread). Konfiguration vor dem
       Aufbau an den Pool weiterreichen. */
    {
        const int effFft = pl_poly_engine_effective_fft_size(eng->fftSize, eng->sampleRate);
        pl_voice_pool_set_engine_config(eng->pool, effFft, eng->osamp);
    }
    pl_voice_pool_set_motor(eng->pool, eng->motor);
    pl_voice_pool_set_psync_window_ms(eng->pool, eng->psyncWindowMs);
    pl_voice_pool_set_multires_short_fft(eng->pool, eng->multiResShortFft);
    pl_voice_pool_set_multires_split_hz(eng->pool,
                                        PL_ATOMIC_LOAD_RLX(&eng->multiResSplitHz));
    /* WP-111: Lookahead-Flag vor dem Pool-Aufbau spiegeln. */
    pl_voice_pool_set_formant_lookahead(eng->pool, eng->formantLookahead);
    pl_voice_pool_prepare(eng->pool, eng->sampleRate, nChannels);
    pl_voice_pool_set_env_adsr(eng->pool,
        PL_ATOMIC_LOAD_RLX(&eng->envAttackMs),
        PL_ATOMIC_LOAD_RLX(&eng->envDecayMs),
        PL_ATOMIC_LOAD_RLX(&eng->envSustainPct),
        PL_ATOMIC_LOAD_RLX(&eng->envReleaseMs));
    pl_voice_pool_set_harmony_env_enabled(eng->pool,
        PL_ATOMIC_LOAD_RLX(&eng->harmonyEnvEnabled));
    eng->dryOverride = NULL;
    eng->dryOverrideLen = 0;
    /* WP-82: Delay-Lines vorallokieren (Allokation nur hier). */
    if (eng->humanize != NULL)
        (void)pl_humanize_prepare(eng->humanize, eng->sampleRate);
    pl_voice_pool_set_spread(eng->pool, PL_ATOMIC_LOAD_RLX(&eng->spread));
    /* WP-100: Unison-Spiegel an den vorbereiteten Pool vererben. */
    pl_voice_pool_set_unison_mode(eng->pool,
                                  PL_ATOMIC_LOAD_RLX(&eng->unisonMode));
    pl_voice_pool_set_glide_ms(eng->pool, eng->glideMs);
    /* WP-92: Portamento-Modus an den vorbereiteten Pool vererben. */
    pl_voice_pool_set_portamento_mode(eng->pool, eng->portamentoMode);
    /* WP-45: frisch gebaute Stimmen-Engines erben den Phase-Lock-Modus. */
    pl_voice_pool_set_phase_lock_mode(eng->pool, eng->phaseLock);
    /* WP-60: Formant-Betriebsart ebenfalls vererben. */
    pl_voice_pool_set_formant_mode(eng->pool, eng->formantMode);
    /* Paket H: Formant-Modell ebenfalls vererben. */
    pl_voice_pool_set_formant_model(eng->pool, eng->formantModel);
    /* WP-62: Formant-Shift-Ratio ebenfalls vererben. */
    pl_voice_pool_set_formant_shift(eng->pool, eng->formantShift);
    /* WP-70a: Praegestaerke ebenfalls vererben. */
    pl_voice_pool_set_formant_mix(eng->pool, eng->formantMix);
    /* WP-62-Rest: LPC-Ordnung ebenfalls vererben. */
    pl_voice_pool_set_lpc_order(eng->pool, eng->lpcOrder);
    /* Paket M: Expressivitaet vererben. */
    pl_voice_pool_set_velocity_depth(eng->pool,
                                     PL_ATOMIC_LOAD_RLX(&eng->velocityDepth));
    pl_voice_pool_set_aftertouch_mode(eng->pool,
                                      PL_ATOMIC_LOAD_RLX(&eng->aftertouchMode));
    /* WP-110: Residual-Shaper je Stimme mit Samplerate/Slot konfigurieren. */
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            pl_voice_char_prepare(&eng->voiceChar[v], v, eng->sampleRate);
            eng->voiceCharWasActive[v] = 0;
        }
    }

    pl_poly_engine_reset(eng);
    eng->prepared = 1;
}

void pl_poly_engine_reset(PL_PolyEngine* eng)
{
    if (eng == NULL)
        return;
    pl_voice_pool_reset(eng->pool);
    if (eng->humanize != NULL)
        pl_humanize_reset(eng->humanize);
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            pl_voice_char_reset(&eng->voiceChar[v]);
            eng->voiceCharWasActive[v] = 0;
        }
    }
    /* WP-99c: Retrigger-Pausenmessung bei jedem Audio-Neustart zuruecksetzen. */
    eng->humUnvoicedMs = 0.0f;
    eng->humWasVoiced = 0;
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            eng->humPrevHarmonyNote[v] = -1;
            eng->humPrevHarmonyActive[v] = 0;
        }
    }
    memset(eng->inFIFO, 0, sizeof(eng->inFIFO));
    memset(eng->voiceFrame, 0, sizeof(eng->voiceFrame));
    eng->fifoIdx = 0;
    eng->prevFramePeak = 0.0f;
    /* WP-100b: Nur der Block-Vergleichswert wird verworfen; f0/voiced selbst
     * bleiben ueber einen Reset erhalten (Audio-Neustart, kein neuer
     * Analyse-Bezug). */
    eng->prevDetF0 = 0.0f;
    /* WP-118: Pitch-Snap/Pull-Tracker neu verankern (Audio-Neustart). */
    eng->snapRefMidi = -1;
    eng->snapRefInit = 0;
    eng->snapCandMidi = -1;
    eng->snapCandHoldMs = 0.0f;
    eng->snapUnvoicedMs = 0.0f;
    eng->snapOnsetPending = 0;
    eng->snapSlowDrift = 0.0;
    eng->snapKeptDev = 0.0;
    /* Der Detection-Zustand (f0/voiced) bleibt ueber einen Reset erhalten:
       Reset ist ein Audio-Neustart, kein neuer Analyse-Bezug. */
    eng->agcGain = 1.0f;
    eng->inRmsSlow = 0.0f;
    eng->wetRmsSlow = 0.0f;
    eng->inRmsFast = 0.0f;
    eng->wetRmsFast = 0.0f;
    eng->agcHoldLeft = 0;
    eng->agcWasActive = 0;
    memset(eng->tbRaw, 0, sizeof(eng->tbRaw));
    memset(eng->tbEnv, 0, sizeof(eng->tbEnv));
    eng->tbActive = 0;
    eng->tbDryRmsSq = 0.0f;
    eng->tbWetRmsSq = 0.0f;
    eng->tbGainCur  = 1.0f;
    eng->tbRmsPrimed = 0;
    eng->periodSnap = 0;
    /* Paket F.1a: Hardware-Mod-Wheel (CC1) ueber Audio-Resets/Transport-Neustarts
     * hinweg bewahren; modWheelCur springt ohne Verzoegerung auf das aktuelle Ziel. */
    eng->modWheelCur = PL_ATOMIC_LOAD_RLX(&eng->modWheelTarget);
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            eng->frameFactor[v] = 1.0f;
            eng->wsolaMatchFrames[v] = 0;
            eng->wsolaResyncLeader[v] = -1;
            eng->wsolaResyncPos[v] = 0;
            eng->wsolaLeaderValid[v] = 0;
            memset(eng->wsolaLeaderBuf[v], 0,
                   sizeof(eng->wsolaLeaderBuf[v]));
        }
    }
    pl_pe_reset_vibrato_lfo(eng);
    /* PL_Mix: Ring/Gate/Limiter zuruecksetzen; die Wet-Glaettung springt dabei
       auf das aktuelle dryWet-Ziel (kein Start-Glide). */
    if (eng->mix != NULL)
        pl_mix_reset(eng->mix);
    if (eng->tb != NULL)
        pl_transient_bypass_reset(eng->tb);
    if (eng->bbSep != NULL)
        pl_beatbox_sep_reset(eng->bbSep);
    if (eng->bbPercRing != NULL && eng->bbPercRingSize > 0)
        memset(eng->bbPercRing, 0,
               (size_t)eng->bbPercRingSize * sizeof(float));
    eng->bbPercWritePos = 0;
    /* WP-96: Sync-Ring und Swell-Huellkurve auf definierten Start setzen. */
    if (eng->syncRing != NULL && eng->syncRingLen > 0)
        memset(eng->syncRing, 0, (size_t)eng->syncRingLen * sizeof(float));
    eng->syncWritePos = 0;
    /* WP-111: Lookahead-Ring und Frame-Puffer auf Null. */
    if (eng->lpcLookRing != NULL)
        memset(eng->lpcLookRing, 0,
               (size_t)PL_POLY_LPC_LOOK_RING * sizeof(float));
    eng->lpcLookPos = 0;
    memset(eng->lpcLookAudio, 0, sizeof(eng->lpcLookAudio));
    eng->swellPos = 1.0;
    eng->swellInFast = 0.0;
    eng->swellInSlow = 0.0;
    eng->swellPluckLeft = 0;
    eng->swellFlushLeft = 0;
    eng->swellPrevVoiced = 0;
    eng->swellGotOnset = 0;
    memset(eng->bbHarm, 0, sizeof(eng->bbHarm));
    memset(eng->bbPerc, 0, sizeof(eng->bbPerc));
    memset(eng->bbPercFrame, 0, sizeof(eng->bbPercFrame));
    eng->lastWetRms = 0.0f;
    PL_ATOMIC_STORE_RLX(&eng->uiBbHarmRms, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiBbPercRms, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiAgcGain, 1.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiTbEnvPeak, 0.0f);
    eng->dryOverride = NULL;
    eng->dryOverrideLen = 0;
}

int pl_poly_engine_get_latency(const PL_PolyEngine* eng)
{
    return pl_pe_latency(eng);
}

int pl_poly_engine_nominal_latency_for_config(
    int motor, int fftSize, int psyncWindowMs, double sampleRate,
    int beatboxEnabled, int formantLookahead, int formantMode,
    int pitchSource, int detectorSyncMode, float detectorSyncMs)
{
    const double sr = (sampleRate > 0.0) ? sampleRate : 48000.0;
    const int fft = (fftSize > 0) ? fftSize : PL_POLY_FFT_SIZE;
    const int look = (formantLookahead != 0
                      && motor != PL_VOICE_MOTOR_VOCODER)
        ? pl_lpc_lookahead_samples(sr) : 0;
    const int base = pl_pe_nominal_base_latency(
        motor, fft, psyncWindowMs, sr, (beatboxEnabled != 0) ? 1 : 0, look);
    int syncActive = 1;
    int ringLen;
    float effMs;

    (void)formantMode;
    if (pitchSource == 0 /* PL_SRC_FREE */
        || pitchSource == 6 /* PL_SRC_FIXED_STACK */)
        syncActive = 0;
    if (detectorSyncMode < PL_POLY_SYNC_OFF
        || detectorSyncMode > PL_POLY_SYNC_MANUAL)
        detectorSyncMode = PL_POLY_SYNC_OFF;
    if (detectorSyncMode == PL_POLY_SYNC_AUTO)
        effMs = 0.0f;   /* Auto-Ziel ist Konfigurationszeit (Detektor) */
    else
        effMs = detectorSyncMs;
    ringLen = poly_next_pow2(
        (int)ceil((double)PL_POLY_SYNC_MAX_MS * 0.001 * sr) + 16);
    return base + pl_pe_nominal_sync_delay(base, sr, detectorSyncMode,
                                          syncActive, effMs, ringLen);
}

void pl_poly_engine_get_wsola_resync(const PL_PolyEngine* eng,
                                     int* samplesOut, int* matchFramesOut)
{
    if (samplesOut != NULL)
        *samplesOut = (eng != NULL) ? eng->wsolaResyncSamples : 0;
    if (matchFramesOut != NULL)
        *matchFramesOut = (eng != NULL) ? eng->wsolaResyncMatchFrames : 0;
}

void pl_poly_engine_set_motor(PL_PolyEngine* eng, int motor)
{
    if (eng == NULL)
        return;
    if (motor < PL_VOICE_MOTOR_VOCODER || motor > PL_VOICE_MOTOR_MULTIRES)
        motor = PL_VOICE_MOTOR_VOCODER;
    eng->motor = motor;
}

int pl_poly_engine_get_motor(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->motor : PL_VOICE_MOTOR_VOCODER;
}

/* ------------------------------------------------------------------------- */
/*                              Note-Events                                  */
/* ------------------------------------------------------------------------- */

int pl_poly_engine_note_on(PL_PolyEngine* eng, int note, int velocity)
{
    int v, hv;
    uint16_t trigMask = 0u;
    if (eng == NULL || eng->pool == NULL)
        return -1;
    /* Stimmen-Index zurueckgeben (fuer den Noten-Spiegel im Swap-Layer). */
    v = pl_voice_pool_note_on_unison(eng->pool, note, velocity,
                                     pl_pe_note_factor(eng, note),
                                     PL_ATOMIC_LOAD_RLX(&eng->unisonMonoMode),
                                     &trigMask);
    /* WP-82: jeder neue Noten-Onset zieht Detune/Scoop/Delay/Mikro-Pegel neu.
     * WP-100: auch jede neu gestartete Unison-Kopie; in Off (1x) ist die Maske
     * exakt (1u << v), also bit-identisch zum Bestand. */
    for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES && hv < PL_MAX_VOICES; ++hv)
        if (trigMask & (uint16_t)(1u << hv))
            pl_humanize_trigger_voice(eng->humanize, hv);
    return v;
}

void pl_poly_engine_note_off(PL_PolyEngine* eng, int note)
{
    if (eng != NULL)
        pl_voice_pool_note_off(eng->pool, note);
}

void pl_poly_engine_all_notes_off(PL_PolyEngine* eng)
{
    if (eng != NULL)
        pl_voice_pool_all_off(eng->pool);
}

int pl_poly_engine_note_on_expr(PL_PolyEngine* eng, int note, int velocity, int channel,
                                int32_t noteId, float initTuneSemis)
{
    int v, hv;
    uint16_t trigMask = 0u;
    if (eng == NULL || eng->pool == NULL) return -1;
    /* WP-87b: base note factor; the per-voice tuning is stored separately and
     * applied once via exprTuneCur in the frame-rate modulation path (never
     * double-counted). With initTuneSemis == 0 this is bit-identical to
     * pl_poly_engine_note_on(). */
    v = pl_voice_pool_note_on_unison_expr(eng->pool, note, velocity, pl_pe_note_factor(eng, note),
                                          PL_ATOMIC_LOAD_RLX(&eng->unisonMonoMode), channel, noteId,
                                          initTuneSemis, &trigMask);
    for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES && hv < PL_MAX_VOICES; ++hv)
        if (trigMask & (uint16_t)(1u << hv)) pl_humanize_trigger_voice(eng->humanize, hv);
    return v;
}

void pl_poly_engine_note_off_expr(PL_PolyEngine* eng, int note, int channel, int32_t noteId)
{
    if (eng != NULL) pl_voice_pool_note_off_expr(eng->pool, note, channel, noteId);
}

void pl_poly_engine_set_voice_tuning_expr(PL_PolyEngine* eng, int note, int channel, int32_t noteId,
                                          float tuneSemis, int snapNow)
{
    if (eng != NULL)
        pl_voice_pool_set_voice_tuning_expr(eng->pool, note, channel, noteId, tuneSemis, snapNow);
}

void pl_poly_engine_set_voice_pressure_expr(PL_PolyEngine* eng, int note, int channel,
                                            int32_t noteId, float pressure01)
{
    if (eng != NULL)
        pl_voice_pool_set_voice_pressure_expr(eng->pool, note, channel, noteId, pressure01);
}

int pl_poly_engine_hold_note(PL_PolyEngine* eng, int note)
{
    if (eng == NULL || eng->pool == NULL || note < 0 || note > 127)
        return -1;
    return pl_voice_pool_hold_note(eng->pool, note, pl_pe_note_factor(eng, note));
}

void pl_poly_engine_release_hold(PL_PolyEngine* eng, int note)
{
    if (eng != NULL)
        pl_voice_pool_note_off(eng->pool, note);
}

int pl_poly_engine_note_takeover(PL_PolyEngine* eng, int note)
{
    if (eng == NULL || eng->pool == NULL)
        return -1;
    return pl_voice_pool_takeover_note(eng->pool, note, pl_pe_note_factor(eng, note));
}

int pl_poly_engine_note_takeover_vel(PL_PolyEngine* eng, int note, int velocity)
{
    int hv;
    uint16_t trigMask = 0u;
    if (eng == NULL || eng->pool == NULL)
        return -1;
    {
        const int v = pl_voice_pool_takeover_unison_vel(
            eng->pool, note, velocity, pl_pe_note_factor(eng, note), &trigMask);
        for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES && hv < PL_MAX_VOICES; ++hv)
            if (trigMask & (uint16_t)(1u << hv))
                pl_humanize_trigger_voice(eng->humanize, hv);
        return v;
    }
}

void pl_poly_engine_snap_factors(PL_PolyEngine* eng)
{
    int nV, v;

    if (eng == NULL || eng->pool == NULL)
        return;

    /* Wirksame Stimmenzahl (WP-46): min(maxVoices, Obergrenze). Im neutralen
     * Default identisch zu maxVoices. */
    nV = pl_voice_pool_get_effective_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES) nV = PL_MAX_VOICES;

    /* Alle klingenden Noten folgen sofort dem aktuellen Ziel (inkl.
     * pitchSemitones/Bend/Vibrato-Offset). */
    for (v = 0; v < nV; v++) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        if (vo == NULL)
            continue;
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING) {
            pl_voice_pool_snap_voice_factor(eng->pool, v,
                                            pl_pe_voice_target_factor_v(eng, v, vo, NULL));
            /* WP-87b: the frame-rate modulation path adds exprTuneCur again;
             * keep the base factor in the smoother without the tuning to
             * avoid double-counting. */
            if (vo->exprTuneCur != 0.0f || vo->exprTuneTarget != 0.0f) {
                const float baseTgt = pl_pe_voice_base_target_factor_v(eng, vo);
                vo->factor = baseTgt;
                vo->startFactor = baseTgt;
                vo->glideCurFactor = baseTgt;
            }
        } else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0) {
            const float tgt = pl_pe_voice_target_factor_note_v(eng, v, vo, vo->pendingNote, NULL);
            if (vo->exprTuneCur != 0.0f || vo->exprTuneTarget != 0.0f) {
                vo->pendingFactor = pl_pe_note_factor(eng, vo->pendingNote);
            } else {
                vo->pendingFactor = tgt;
            }
        }
    }
}


/* ------------------------------------------------------------------------- */
/*                              Diagnose                                     */
/* ------------------------------------------------------------------------- */

int pl_poly_engine_active_voices(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? pl_voice_pool_active_count(eng->pool) : 0;
}

int pl_poly_engine_voice_note(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return -1;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->note : -1;
}

int pl_poly_engine_voice_state(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return PL_VOICE_IDLE;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->state : PL_VOICE_IDLE;
}

float pl_poly_engine_voice_factor(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return 0.0f;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    if (vo == NULL)
        return 0.0f;
    if (vo->state == PL_VOICE_IDLE || vo->state == PL_VOICE_PRIMING)
        return 0.0f;
    return vo->appliedFactor;
}

int pl_poly_engine_voice_direct_active(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return 0;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->directWasRun : 0;
}

float pl_poly_engine_voice_gain(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return 0.0f;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->gain : 0.0f;
}

float pl_poly_engine_voice_pan(const PL_PolyEngine* eng, int v, int ch)
{
    PL_Voice* vo;
    if (eng == NULL || ch < 0 || ch >= PL_MAX_CHANNELS)
        return 0.0f;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->panGain[ch] : 0.0f;
}

float pl_poly_engine_voice_smoothed_factor(const PL_PolyEngine* eng, int v)
{
    if (eng == NULL)
        return 1.0f;
    return pl_voice_pool_get_smoothed_factor(eng->pool, v);
}

float pl_poly_engine_last_wet_rms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? sqrtf(eng->lastWetRms + 1e-12f) : 0.0f;
}

float pl_poly_engine_gate_gain(const PL_PolyEngine* eng)
{
    if (eng == NULL || eng->mix == NULL)
        return 0.0f;
    return pl_mix_gate_gain(eng->mix);
}

float pl_poly_engine_bb_harm_rms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->uiBbHarmRms) : 0.0f;
}

float pl_poly_engine_bb_perc_rms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->uiBbPercRms) : 0.0f;
}

float pl_poly_engine_agc_gain(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->uiAgcGain) : 1.0f;
}

float pl_poly_engine_tb_env_peak(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->uiTbEnvPeak) : 0.0f;
}

float pl_poly_engine_voice_burst_gain(const PL_PolyEngine* eng, int voice)
{
    PL_Voice* vo;
    if (eng == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 1.0f;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, voice);
    if (vo == NULL || vo->lpc == NULL)
        return 1.0f;
    return (float)pl_lpc_get_burst_gain((const PL_Lpc*)vo->lpc);
}

void pl_poly_engine_get_counters(const PL_PolyEngine* eng,
                                 PL_PolyVoiceCounters* out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (eng == NULL)
        return;
    out->voicesProcessed   = PL_ATOMIC_LOAD_RLX(&eng->ctrProcessed);
    out->voicesSkippedIdle = PL_ATOMIC_LOAD_RLX(&eng->ctrSkipped);
    out->voicePrimeBlocks  = PL_ATOMIC_LOAD_RLX(&eng->ctrPrimeBlocks);
    out->voiceFrames       = PL_ATOMIC_LOAD_RLX(&eng->ctrFrames);
}

int pl_poly_engine_get_formant_diag(const PL_PolyEngine* eng, float* srcK,
                                    float* nnK, int maxK, float* factorOut)
{
    if (eng == NULL || eng->pool == NULL)
        return 0;
    return pl_voice_pool_get_formant_diag(eng->pool, srcK, nnK, maxK,
                                          factorOut);
}

int pl_poly_engine_get_formant_src_diag(const PL_PolyEngine* eng, float* srcK,
                                        int maxK, float* factorOut,
                                        long long* timeOut, int* activeOut)
{
    if (eng == NULL || eng->pool == NULL) {
        if (factorOut != NULL) *factorOut = 1.0f;
        if (timeOut != NULL) *timeOut = 0;
        if (activeOut != NULL) *activeOut = 0;
        return 0;
    }
    return pl_voice_pool_get_formant_src_diag(eng->pool, srcK, maxK, factorOut,
                                              timeOut, activeOut);
}

int pl_poly_engine_compute_formant_nn_diag(const PL_PolyEngine* eng,
                                           const float* srcK, int nSrcK,
                                           float factor, long long lpcTime,
                                           int lpcActive, float* nnK,
                                           int maxNnK)
{
    if (eng == NULL || eng->pool == NULL)
        return 0;
    return pl_voice_pool_compute_formant_nn_diag(eng->pool, srcK, nSrcK, factor,
                                                 lpcTime, lpcActive, nnK,
                                                 maxNnK);
}
