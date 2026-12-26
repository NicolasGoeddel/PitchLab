/*
 * PitchLab - Poly-Swap: lifecycle, build, priming, swap/GC & process
 * (WP-121 Stage 2 split from monolithic pl_poly_swap.c).
 */

#include "pl_poly_swap_internal.h"

int pl_ps_clamp_fft(int fft)
{
    if (fft < 512)   return 512;
    if (fft > 16384) return 16384;
    return fft;
}

int pl_ps_clamp_osamp(int os)
{
    if (os < 2)  return 2;
    if (os > 32) return 32;
    return os;
}


/* Neue Engine vollstaendig bauen (Message-Thread, Allokation erlaubt). */
static PL_PolyEngine* build_engine(PL_PolySwap* s, int fft, int osamp,
                                   int motor)
{
    PL_PolyEngine* e;
    PL_EngineBuildConfig cfg;
    int v;

    if (s->testFailBuilds > 0) {
        s->testFailBuilds--;
        return NULL;
    }

    s->buildCount++;
    e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;

    cfg.fftSize            = fft;
    cfg.osamp              = osamp;
    cfg.motor              = motor;
    cfg.psyncWindowMs      = PL_POLY_LOAD_RLX(&s->psyncWindowMs);
    cfg.multiResShortFft   = PL_POLY_LOAD_RLX(&s->multiResShortFft);
    cfg.beatboxBypass      = PL_POLY_LOAD_RLX(&s->beatboxBypass);
    cfg.formantLookahead   = PL_POLY_LOAD_RLX(&s->formantLookahead);
    cfg.detectorSyncMs     = PL_POLY_LOAD_RLX(&s->detectorSyncMs);
    cfg.detectorSyncMode   = PL_POLY_LOAD_RLX(&s->detectorSyncMode);
    cfg.detectorSyncAutoMs = PL_POLY_LOAD_RLX(&s->detectorSyncAutoMs);
    cfg.syncActiveForMode  = PL_POLY_LOAD_RLX(&s->syncActiveForMode);
    pl_poly_engine_apply_build_config(e, &cfg);

    pl_poly_engine_prepare(e, s->sampleRate, s->nChannels, s->maxBlock);
    pl_ps_apply_params(s, e);
    pl_poly_engine_set_detected_f0(e, PL_POLY_LOAD_RLX(&s->detF0),
                                   PL_POLY_LOAD_RLX(&s->detVoiced));

    {
        int mode = PL_POLY_LOAD_RLX(&s->liveMirror.unisonMode);
        int maxV = PL_POLY_LOAD_RLX(&s->liveMirror.maxVoices);
        if (mode == PL_UNISON_OFF) {
            for (v = 0; v < maxV && v < PL_MAX_VOICES; v++) {
                int note = atomic_load_explicit(&s->voiceNote[v],
                                                memory_order_relaxed);
                int vel  = atomic_load_explicit(&s->voiceVelocity[v],
                                                memory_order_relaxed);
                if (note >= 0)
                    pl_poly_engine_note_on(e, note, vel > 0 ? vel : 100);
            }
        } else {
            uint8_t seen[128];
            memset(seen, 0, sizeof(seen));
            for (v = 0; v < maxV && v < PL_MAX_VOICES; v++) {
                int note = atomic_load_explicit(&s->voiceNote[v],
                                                memory_order_relaxed);
                int vel  = atomic_load_explicit(&s->voiceVelocity[v],
                                                memory_order_relaxed);
                int clone = atomic_load_explicit(&s->voiceIsClone[v],
                                                 memory_order_relaxed);
                if (note < 0 || clone)
                    continue;
                if (seen[note & 127])
                    continue;
                seen[note & 127] = 1;
                pl_poly_engine_note_on(e, note, vel > 0 ? vel : 100);
            }
            pl_poly_engine_reconcile_unison_now(e);
        }
    }
    return e;
}

/* Letztes Eingangssample `back` Schritte vor "jetzt" (0 = juengstes). */
static float hist_get(const PL_PolySwap* s, int ch, int back)
{
    int idx;
    if (s->histLen <= 0 || back < 0 || back >= s->histCount
        || s->hist[ch] == NULL)
        return 0.0f;
    idx = s->histPos - 1 - back;
    while (idx < 0)
        idx += s->histLen;
    return s->hist[ch][idx];
}

/* Roh-Eingang in den Historie-Ring schreiben (VOR einem In-Place-Write). */
static void hist_push(PL_PolySwap* s, const float* const* in, int nCh, int n)
{
    int i, ch;
    if (!PL_POLY_LOAD_RLX(&s->enabled) || s->hist[0] == NULL
        || s->histLen <= 0)
        return;
    for (i = 0; i < n; i++) {
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
            const float* src = (ch < nCh && in[ch] != NULL) ? in[ch]
                              : (in[0] != NULL ? in[0] : NULL);
            s->hist[ch][s->histPos] = (src != NULL) ? src[i] : 0.0f;
        }
        s->histPos++;
        if (s->histPos >= s->histLen)
            s->histPos = 0;
        if (s->histCount < s->histLen)
            s->histCount++;
        s->histAbs++;
    }
}

/* Sample mit absolutem Historie-Index `absIdx` (0 = erstes je gepushtes
 * Sample). Liefert 0.0f, wenn der Index nicht (mehr) in der Historie liegt. */
static float hist_get_abs(const PL_PolySwap* s, int ch, long long absIdx)
{
    long long back = (s->histAbs - 1) - absIdx;
    if (back < 0 || back >= (long long)s->histCount)
        return 0.0f;
    return hist_get(s, ch, (int)back);
}

/* Priming-Bedarf fuer eine Engine mit FFT `fft`.
 *
 * Fachlich notwendig ist genau die Gruppenlaufzeit der neuen Engine
 * (FRAME + fft): Nach dem Einspeisen dieser Anzahl Samples liefert die Engine
 * ab dem naechsten Sample ein gueltiges Ausgangssample (die Impulsantwort
 * onsetet bei FRAME+fft, siehe Q1/Latenzmatrix). Das frueher zusaetzlich
 * geprimte zweite FRAME war nicht erforderlich; der Fade startet erst nach
 * vollstaendigem Priming. A/B-Null, Latenzmatrix und Offline-Goldens sind
 * davon nicht beruehrt (sie nutzen pl_poly_swap nicht). */
static int prime_need_for_fft(int fft)
{
    if (fft < 0) fft = 0;
    return PL_POLY_FRAME_SIZE + fft;
}

/* Startet das Catch-Up-Priming fuer die aus `pending` entnommene Engine.
 * Der Cursor beginnt `need` Samples hinter der Gegenwart und holt bis exakt
 * zum Stand VOR dem aktuellen Block auf (Rueckstand 0 Samples). */
static void begin_priming(PL_PolySwap* s, PL_PolyEngine* engine,
                          int fft, int osamp, int motor)
{
    /* WP-48b: Der Priming-Bedarf ist die Latenz der NEUEN Engine. Beim Vocoder
     * ist das FRAME + FFT, bei PSOLA der Synthese-Offset. */
    int need = pl_poly_engine_get_latency(engine);
    if (need <= 0)
        need = prime_need_for_fft(fft);
    if (need > s->histCount)
        need = s->histCount;            /* nicht mehr verfuegbar -> kuerzen */
    if (need < 0)
        need = 0;

    s->priming        = engine;
    s->primingFft     = fft;
    s->primingOsamp   = osamp;
    s->primingMotor   = motor;
    s->primingBeatboxBypass = pl_poly_engine_get_beatbox_bypass(engine);
    s->primeNeed      = need;
    s->primeFed       = 0;
    atomic_store_explicit(&s->primeRemaining, need, memory_order_relaxed);
    s->primeCursorAbs = s->histAbs - need;
    atomic_store_explicit(&s->lastPrimeChunk, 0, memory_order_relaxed);
}

/* Ein Priming-Haeppchen (Audio-Thread, keine Allokation): fuehrt hoechstens
 * `budget` (<= maxBlock) Samples chronologisch in die neue Engine ein.
 * Rueckgabe = tatsaechlich geprimte Samples (0, wenn nichts zu tun). */
static int prime_step(PL_PolySwap* s, int budget)
{
    int n, k, ch;
    long long remaining;

    if (s->priming == NULL)
        return 0;
    remaining = s->histAbs - s->primeCursorAbs;
    if (remaining <= 0) {
        atomic_store_explicit(&s->primeRemaining, 0, memory_order_relaxed);
        return 0;
    }

    n = (int)remaining;
    if (n > budget)
        n = budget;
    if (n > s->maxBlock)               /* Scratch-Groesse nicht ueberschreiten */
        n = s->maxBlock;
    if (n <= 0)
        return 0;

    for (k = 0; k < n; k++) {
        long long absIdx = s->primeCursorAbs + k;
        for (ch = 0; ch < s->nChannels; ch++)
            s->scratchB[ch][k] = hist_get_abs(s, ch, absIdx);
    }
    {
        const float* inPtr[PL_MAX_CHANNELS];
        float* outPtr[PL_MAX_CHANNELS];
        for (ch = 0; ch < s->nChannels; ch++) {
            inPtr[ch]  = s->scratchB[ch];
            outPtr[ch] = s->scratchA[ch];   /* Ausgabe verwerfen */
        }
        pl_poly_engine_process(s->priming, inPtr, outPtr, s->nChannels, n);
    }

    s->primeFed       += n;
    s->primeCursorAbs += n;
    remaining = s->histAbs - s->primeCursorAbs;
    if (remaining < 0)
        remaining = 0;
    atomic_store_explicit(&s->primeRemaining, (int)remaining,
                          memory_order_relaxed);
    return n;
}


PL_PolySwap* pl_poly_swap_create(void)
{
    PL_PolySwap* s = (PL_PolySwap*)calloc(1, sizeof(PL_PolySwap));
    int v;

    if (s == NULL)
        return NULL;

    atomic_init(&s->paramGen, 0u);
    s->activeSeenGen = 0u;
    s->fadingSeenGen = 0u;
    atomic_init(&s->cachedLatency, pl_latency_samples(PL_POLY_FFT_SIZE));
    atomic_init(&s->retiredHead, 0u);
    atomic_init(&s->retiredTail, 0u);
    for (v = 0; v < PL_SWAP_RETIRED_CAP; ++v)
        atomic_init(&s->retiredRing[v], NULL);
    atomic_init(&s->diagBusy, 0);
    pl_ps_diag_init_defaults(s);
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    memset(&s->diagNn, 0, sizeof(s->diagNn));
    s->diagNnInit = 0;
    s->diagNnModel = 0;
    s->diagNnTime = 0;
    s->diagNnBlend = 1.0f;
#endif

    s->sampleRate    = 48000.0;
    s->nChannels     = 1;
    s->maxBlock      = PL_POLY_FRAME_SIZE;
    s->fftSize       = PL_POLY_FFT_SIZE;
    s->osamp         = PL_POLY_OSAMP;
    s->targetFft     = PL_POLY_FFT_SIZE;
    s->targetOsamp   = PL_POLY_OSAMP;
    {
        PL_EngineLiveParams liveDefs;
        pl_engine_live_defaults(&liveDefs);
        pl_engine_live_atomic_init(&s->liveMirror, &liveDefs);
    }
    s->dryOverride = NULL;
    s->dryOverrideLen = 0;
    PL_POLY_STORE_RLX(&s->detF0, 0.0f);
    PL_POLY_STORE_RLX(&s->detVoiced, 0);

    atomic_init(&s->active, NULL);
    atomic_init(&s->pending, NULL);
    atomic_init(&s->fadingFlag, 0);
    atomic_init(&s->desiredFft, s->targetFft);
    atomic_init(&s->desiredOsamp, s->targetOsamp);
    atomic_init(&s->desiredMotor, PL_VOICE_MOTOR_VOCODER);
    atomic_init(&s->activeMotor, PL_VOICE_MOTOR_VOCODER);
    atomic_init(&s->pendingMotor, PL_VOICE_MOTOR_VOCODER);
    atomic_init(&s->psyncWindowMs, 40);
    atomic_init(&s->detectorSyncMs, 0.0f);
    atomic_init(&s->detectorSyncMode, PL_POLY_SYNC_OFF);
    atomic_init(&s->detectorSyncAutoMs, 0.0f);
    /* Direkt genutzte Swaps (Tests) sind freigegeben; PL_Instance setzt den
     * Wert aus (Pitch Mode, Pitch Reference) explizit. */
    atomic_init(&s->syncActiveForMode, 1);
    atomic_init(&s->multiResShortFft, PL_MULTIRES_SHORT_AUTO);
    atomic_init(&s->beatboxBypass, 0);
    atomic_init(&s->activeBeatboxBypass, 0);
    atomic_init(&s->pendingBeatboxBypass, 0);
    atomic_init(&s->formantLookahead, 0);
    atomic_init(&s->activeFormantLookahead, 0);
    atomic_init(&s->desiredSeq, 0u);
    atomic_init(&s->builtSeq, 0u);
    atomic_init(&s->activeFft, s->targetFft);
    atomic_init(&s->activeOsamp, s->targetOsamp);
    atomic_init(&s->pendingFft, s->targetFft);
    atomic_init(&s->pendingOsamp, s->targetOsamp);
    s->priming = NULL;
    s->primeNeed = 0;
    atomic_init(&s->primeRemaining, 0);
    s->primeFed = 0;
    s->primeCursorAbs = 0;
    s->primingFft = s->targetFft;
    s->primingOsamp = s->targetOsamp;
    s->primingMotor = PL_VOICE_MOTOR_VOCODER;
    s->primingBeatboxBypass = 0;
    s->histAbs = 0;
    s->histLen = 0;
    atomic_init(&s->lastPrimeChunk, 0);
    s->testFailBuilds = 0;
    s->buildCount = 0;
    /* WP-100c: Portamento-Default ist Off (-1), NICHT 0 (Overlap). */
    for (v = 0; v < PL_MAX_VOICES; v++) {
        atomic_init(&s->voiceNote[v], -1);
        atomic_init(&s->voiceVelocity[v], 127);
        atomic_init(&s->voiceIsClone[v], 0);
        /* WP-46 Schritt 5: Override startet neutral (ungueltig). */
    }

    return s;
}


void pl_poly_swap_destroy(PL_PolySwap** sp)
{
    PL_PolySwap* s;
    PL_PolyEngine* p;
    uint32_t head, tail;
    int ch;

    if (sp == NULL || *sp == NULL)
        return;
    s = *sp;

    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_destroy(&a);
    }
    if (s->fading != NULL)
        pl_poly_engine_destroy(&s->fading);
    if (s->priming != NULL)
        pl_poly_engine_destroy(&s->priming);
    p = atomic_load(&s->pending);
    if (p != NULL)
        pl_poly_engine_destroy(&p);
    head = atomic_load_explicit(&s->retiredHead, memory_order_acquire);
    tail = atomic_load_explicit(&s->retiredTail, memory_order_acquire);
    while (tail != head) {
        PL_PolyEngine* r = atomic_load_explicit(
            &s->retiredRing[tail & (PL_SWAP_RETIRED_CAP - 1u)],
            memory_order_acquire);
        if (r != NULL)
            pl_poly_engine_destroy(&r);
        atomic_store_explicit(&s->retiredRing[tail & (PL_SWAP_RETIRED_CAP - 1u)],
                              NULL, memory_order_relaxed);
        tail++;
    }
    atomic_store_explicit(&s->retiredTail, tail, memory_order_release);

    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        free(s->scratchA[ch]);
        free(s->scratchB[ch]);
        free(s->hist[ch]);
    }
    free(s);
    *sp = NULL;
}

void pl_poly_swap_prepare(PL_PolySwap* s, double sampleRate, int nChannels,
                          int maxBlock, int fftSize, int osamp, int maxVoices)
{
    int ch, v;

    if (s == NULL)
        return;

    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_MAX_CHANNELS) nChannels = PL_MAX_CHANNELS;
    if (maxBlock < PL_POLY_FRAME_SIZE) maxBlock = PL_POLY_FRAME_SIZE;

    s->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    s->nChannels  = nChannels;
    s->maxBlock   = maxBlock;
    PL_POLY_STORE_RLX(&s->liveMirror.maxVoices, (maxVoices < 1) ? 1
                  : (maxVoices > PL_MAX_VOICES) ? PL_MAX_VOICES : maxVoices);

    s->fadeSamples = (int)(PL_SWAP_FADE_MS * 0.001f * (float)s->sampleRate + 0.5f);
    if (s->fadeSamples < 1) s->fadeSamples = 1;

    /* Dynamische Historie: muss FRAME + 16384-FFT + 100 ms + maxBlock + Reserve
     * fassen (bei 96 kHz mit Sync/Beatbox/Lookahead sonst zu klein). */
    s->histLen = PL_POLY_FRAME_SIZE + 16384
               + (int)(0.10 * s->sampleRate) + maxBlock + 2048;
    if (s->histLen < 16384)
        s->histLen = 16384;

    /* Puffer (neu) allokieren. */
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        free(s->scratchA[ch]);
        free(s->scratchB[ch]);
        free(s->hist[ch]);
        s->scratchA[ch] = (float*)malloc((size_t)maxBlock * sizeof(float));
        s->scratchB[ch] = (float*)malloc((size_t)maxBlock * sizeof(float));
        s->hist[ch]     = (float*)calloc((size_t)s->histLen, sizeof(float));
    }
    s->histPos = 0;
    s->histCount = 0;
    s->histAbs = 0;
    atomic_store_explicit(&s->lastPrimeChunk, 0, memory_order_relaxed);

    /* Alte Instanzen sicher freigeben (prepare = voller Neustart). */
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_destroy(&a);
    }
    if (s->fading != NULL)
        pl_poly_engine_destroy(&s->fading);
    if (s->priming != NULL)
        pl_poly_engine_destroy(&s->priming);
    s->priming = NULL;
    atomic_store_explicit(&s->primeRemaining, 0, memory_order_relaxed);
    s->primeNeed = 0;
    s->primeFed = 0;
    {
        PL_PolyEngine* p = atomic_exchange(&s->pending, NULL);
        if (p != NULL) pl_poly_engine_destroy(&p);
        uint32_t head = atomic_load_explicit(&s->retiredHead,
                                             memory_order_acquire);
        uint32_t tail = atomic_load_explicit(&s->retiredTail,
                                             memory_order_acquire);
        while (tail != head) {
            PL_PolyEngine* r = atomic_load_explicit(
                &s->retiredRing[tail & (PL_SWAP_RETIRED_CAP - 1u)],
                memory_order_acquire);
            if (r != NULL)
                pl_poly_engine_destroy(&r);
            atomic_store_explicit(
                &s->retiredRing[tail & (PL_SWAP_RETIRED_CAP - 1u)],
                NULL, memory_order_relaxed);
            tail++;
        }
        atomic_store_explicit(&s->retiredTail, tail, memory_order_release);
    }
    s->fading = NULL;
    s->fadePos = 0;
    atomic_store(&s->fadingFlag, 0);
    s->activeSeenGen = 0u;
    s->fadingSeenGen = 0u;

    /* Noten-Spiegel leeren, BEVOR die Engine gebaut wird. Der Faktor-Override
     * startet ebenfalls neutral; REFERENCE setzt ihn im ersten Audioblock. */
    for (v = 0; v < PL_MAX_VOICES; v++) {
        atomic_store(&s->voiceNote[v], -1);
        atomic_store(&s->voiceVelocity[v], 127);
        PL_POLY_STORE_RLX(&s->liveMirror.ovrValid[v], 0);
        PL_POLY_STORE_RLX(&s->liveMirror.ovrFactor[v], 1.0f);
    }

    s->targetFft   = pl_ps_clamp_fft(fftSize);
    s->targetOsamp = pl_ps_clamp_osamp(osamp);
    s->fftSize     = s->targetFft;
    s->osamp       = s->targetOsamp;

    /* WP-48b: Ein vor prepare() gesetzter Motor-Wunsch bleibt erhalten und
     * wird in die Startkonfiguration uebernommen (Instanz wendet die Requests
     * VOR pl_poly_swap_prepare an). */
    {
        const int dm = atomic_load_explicit(&s->desiredMotor,
                                            memory_order_relaxed);
        const int startMotor =
            (dm == PL_VOICE_MOTOR_PSOLA || dm == PL_VOICE_MOTOR_PSYNC
             || dm == PL_VOICE_MOTOR_WSOLA || dm == PL_VOICE_MOTOR_MULTIRES)
                ? dm : PL_VOICE_MOTOR_VOCODER;

        /* Wunsch == gebauter Zustand: kein offener Reconfigure-Wunsch. */
        atomic_store(&s->desiredFft, s->fftSize);
        atomic_store(&s->desiredOsamp, s->osamp);
        atomic_store(&s->desiredMotor, startMotor);
        atomic_store(&s->desiredSeq, 0u);
        atomic_store(&s->builtSeq, 0u);

        /* Initiale Engine ist sofort aktiv -> gemeldete Konfiguration =
         * Startkonfig. */
        atomic_store(&s->activeFft, s->fftSize);
        atomic_store(&s->activeOsamp, s->osamp);
        atomic_store(&s->pendingFft, s->fftSize);
        atomic_store(&s->pendingOsamp, s->osamp);
        atomic_store(&s->activeMotor, startMotor);
        atomic_store(&s->pendingMotor, startMotor);
        {
            const int bb = atomic_load_explicit(&s->beatboxBypass,
                                                memory_order_relaxed) ? 1 : 0;
            atomic_store(&s->activeBeatboxBypass, bb);
            atomic_store(&s->pendingBeatboxBypass, bb);
            atomic_store(&s->activeFormantLookahead,
                atomic_load_explicit(&s->formantLookahead,
                                     memory_order_relaxed) ? 1 : 0);
        }

        {
            PL_PolyEngine* na = build_engine(s, s->fftSize, s->osamp,
                                             startMotor);
            const int lat = (na != NULL) ? pl_poly_engine_get_latency(na)
                                         : pl_latency_samples(pl_poly_engine_effective_fft_size(
                                               s->fftSize, s->sampleRate));
            PL_POLY_ACTIVE_STORE(s, na);
            s->prepared = (na != NULL);
            s->activeSeenGen = atomic_load_explicit(&s->paramGen,
                                                    memory_order_acquire);
            atomic_store_explicit(&s->cachedLatency, lat,
                                  memory_order_release);
            pl_ps_diag_publish(s);
        }
    }
}

void pl_poly_swap_reset(PL_PolySwap* s)
{
    if (s == NULL)
        return;
    /* Paket F.1a: s->liveMirror.modWheel nicht nullen - das Hardware-Mod-Wheel bleibt ueber
     * Transport-/Audio-Resets hinweg stehen (Initialisierung auf 0 in create()). */
    PL_POLY_STORE_RLX(&s->liveMirror.channelPressure, 0.0f);
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_reset(a);
    }
    if (s->fading != NULL)
        pl_poly_engine_reset(s->fading);
    s->fadePos = 0;
    s->histPos = 0;
    s->histCount = 0;
    s->histAbs = 0;
    atomic_store_explicit(&s->lastPrimeChunk, 0, memory_order_relaxed);
    if (s->hist[0] != NULL && s->histLen > 0) {
        int ch;
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
            memset(s->hist[ch], 0, (size_t)s->histLen * sizeof(float));
    }
    pl_ps_diag_publish(s);
}

void pl_poly_swap_set_enabled(PL_PolySwap* s, int enabled)
{
    int on = enabled ? 1 : 0;
    if (s == NULL)
        return;
    if (PL_POLY_LOAD_RLX(&s->enabled) == on)
        return;
    PL_POLY_STORE_RLX(&s->enabled, on);
    /* Beim Einschalten wird ein bereits hinterlegter Wunsch vom naechsten
     * Service (collect_garbage) abgearbeitet; hier wird nichts gebaut. */
}


/* ------------------------------------------------------------------------- */
/*                              Latenz / Swap                                */
/* ------------------------------------------------------------------------- */

int pl_poly_swap_get_latency(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    int lat;
    if (m == NULL)
        return pl_latency_samples(PL_POLY_FFT_SIZE);
    /* Latenz der AKTIVEN Engine ohne Fremd-Thread-Zugriff auf active: der
     * Audio-Thread pflegt cachedLatency bei prepare()/Aktivierung. */
    lat = atomic_load_explicit(&m->cachedLatency, memory_order_acquire);
    if (lat > 0)
        return lat;
    {
        int fft = atomic_load_explicit(&m->activeFft, memory_order_acquire);
        if (fft <= 0)
            fft = PL_POLY_FFT_SIZE;
        return pl_latency_samples(fft);
    }
}

int pl_poly_swap_active_fft(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    return (m != NULL)
        ? atomic_load_explicit(&m->activeFft, memory_order_acquire) : 0;
}

int pl_poly_swap_active_osamp(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    return (m != NULL)
        ? atomic_load_explicit(&m->activeOsamp, memory_order_acquire) : 0;
}

int pl_poly_swap_last_prime_samples(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->lastPrimeChunk,
                               memory_order_relaxed)
        : 0;
}

int pl_poly_swap_prime_remaining(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->primeRemaining,
                               memory_order_relaxed)
        : 0;
}

int pl_poly_swap_is_fading(const PL_PolySwap* s)
{
    return (s != NULL) ? atomic_load(&((PL_PolySwap*)s)->fadingFlag) : 0;
}

int pl_poly_swap_desired_fft(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->desiredFft, memory_order_relaxed)
        : 0;
}

int pl_poly_swap_desired_osamp(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->desiredOsamp, memory_order_relaxed)
        : 0;
}

int pl_poly_swap_pending(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    unsigned want, done;
    if (m == NULL)
        return 0;
    want = atomic_load_explicit(&m->desiredSeq, memory_order_acquire);
    done = atomic_load_explicit(&m->builtSeq, memory_order_relaxed);
    /* Reine Gleichheit -> auch nach einem Seq-Ueberlauf korrekt (kein
     * "pending forever"). */
    return (want != done) ? 1 : 0;
}

void pl_poly_swap_test_fail_builds(PL_PolySwap* s, int count)
{
    if (s == NULL)
        return;
    s->testFailBuilds = (count > 0) ? count : 0;
}

unsigned pl_poly_swap_build_count(const PL_PolySwap* s)
{
    return (s != NULL) ? s->buildCount : 0u;
}


int pl_poly_swap_get_motor(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->activeMotor,
                               memory_order_acquire)
        : PL_VOICE_MOTOR_VOCODER;
}

int pl_poly_swap_desired_motor(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->desiredMotor,
                               memory_order_relaxed)
        : PL_VOICE_MOTOR_VOCODER;
}

/* Message-Thread-Service: baut in einer Schleife, bis Soll == Ist. Hoechstens
 * EIN Build pro Aufruf (nur ein pending-Slot); verbleibende Wuensche werden beim
 * naechsten Service abgearbeitet. Bei Fehlschlag bleibt der Wunsch bestehen
 * (builtSeq unveraendert, targetFft/Latenz unveraendert) und der naechste
 * Service-Versuch wiederholt ihn. Zwischenstaende werden uebersprungen, der
 * jeweils aktuelle Wunsch wird verwendet. */
static void run_build_service(PL_PolySwap* s)
{
    for (;;) {
        unsigned seq;
        int fft, os, motor;
        PL_PolyEngine* ne;
        uint32_t rHead, rTail;

        if (!s->prepared || !PL_POLY_LOAD_RLX(&s->enabled))
            return;
        if (atomic_load(&s->fadingFlag))
            return;
        if (atomic_load_explicit(&s->pending, memory_order_relaxed) != NULL)
            return;
        /* Retired-Ring nie volllaufen lassen: hoechstens CAP-1 offene
         * ausgemusterte Engines, damit der Audio-Thread nicht ueberschreibt. */
        rHead = atomic_load_explicit(&s->retiredHead, memory_order_acquire);
        rTail = atomic_load_explicit(&s->retiredTail, memory_order_relaxed);
        if ((uint32_t)(rHead - rTail) >= (uint32_t)(PL_SWAP_RETIRED_CAP - 1))
            return;

        seq = atomic_load_explicit(&s->desiredSeq, memory_order_acquire);
        if (seq == atomic_load_explicit(&s->builtSeq, memory_order_relaxed))
            return;                          /* Soll == Ist */

        fft = atomic_load_explicit(&s->desiredFft, memory_order_relaxed);
        os  = atomic_load_explicit(&s->desiredOsamp, memory_order_relaxed);
        motor = atomic_load_explicit(&s->desiredMotor, memory_order_relaxed);

        /* Ein Build pro Service, auch wenn die (koalescierten) Wuensche wieder
         * auf die bereits gebaute Konfiguration zurueckfuehren (D2: genau ein
         * Build). Steady-State ohne neuen Wunsch kommt hier gar nicht an, weil
         * reconfigure() unveraenderte Wuensche dedupliziert. */
        ne = build_engine(s, fft, os, motor);
        if (ne == NULL) {
            /* Fehler: Wunsch + gemeldete Latenz bleiben unveraendert; der
             * naechste Service versucht es erneut. */
            return;
        }

        /* Build-Spiegel fortschreiben. Die GEMELDETE (aktive) Konfiguration
         * bleibt unveraendert, bis die neue Engine im Audio-Thread aktiviert
         * wird (nach vollstaendigem Priming). */
        s->fftSize     = fft;
        s->osamp       = os;
        s->targetFft   = fft;
        s->targetOsamp = os;
        atomic_store_explicit(&s->pendingFft, fft, memory_order_relaxed);
        atomic_store_explicit(&s->pendingOsamp, os, memory_order_relaxed);
        atomic_store_explicit(&s->pendingMotor, motor, memory_order_relaxed);
        atomic_store_explicit(&s->builtSeq, seq, memory_order_relaxed);
        atomic_store_explicit(&s->pending, ne, memory_order_release);
        return;                              /* ein Build pro Service */
    }
}

void pl_poly_swap_collect_garbage(PL_PolySwap* s)
{
    uint32_t head, tail;

    if (s == NULL)
        return;

    /* Alle ausgemusterten Instanzen freigeben (nur hier, NIE im Audio-Thread). */
    head = atomic_load_explicit(&s->retiredHead, memory_order_acquire);
    tail = atomic_load_explicit(&s->retiredTail, memory_order_relaxed);
    while (tail != head) {
        const uint32_t idx = tail & (PL_SWAP_RETIRED_CAP - 1u);
        PL_PolyEngine* r = atomic_load_explicit(&s->retiredRing[idx],
                                                memory_order_acquire);
        if (r != NULL)
            pl_poly_engine_destroy(&r);
        atomic_store_explicit(&s->retiredRing[idx], NULL,
                              memory_order_relaxed);
        tail++;
    }
    atomic_store_explicit(&s->retiredTail, tail, memory_order_release);

    /* Offene Wuensche bis Soll == Ist abarbeiten. */
    run_build_service(s);
}

/* ------------------------------------------------------------------------- */
/*                              Verarbeitung                                 */
/* ------------------------------------------------------------------------- */

static void swap_forward_dry_override(PL_PolyEngine* e, const float* ov,
                                      int ovLen, int pos, int n)
{
    if (e == NULL)
        return;
    if (ov != NULL && ovLen > pos) {
        int len = ovLen - pos;
        if (len > n)
            len = n;
        pl_poly_engine_set_dry_override(e, ov + pos, len);
    } else {
        pl_poly_engine_set_dry_override(e, NULL, 0);
    }
}

void pl_poly_swap_process(PL_PolySwap* s, const float* const* in,
                          float* const* out, int nCh, int nSamples)
{
    int pos, ch;
    const float* dryOv = NULL;
    int dryOvLen = 0;

    if (s == NULL)
        return;

    /* WP-114: Der Dry-Override gilt genau fuer diesen process()-Aufruf. */
    dryOv = s->dryOverride;
    dryOvLen = s->dryOverrideLen;
    s->dryOverride = NULL;
    s->dryOverrideLen = 0;

    if (!s->prepared || PL_POLY_ACTIVE_LOAD(s) == NULL || nSamples <= 0)
        return;

    if (nCh < 1) nCh = 1;
    if (nCh > PL_MAX_CHANNELS) nCh = PL_MAX_CHANNELS;

    atomic_store_explicit(&s->lastPrimeChunk, 0, memory_order_relaxed);

    /* Blockgranularer Parameter-Sync (Audio-Thread): wendet geaenderte
     * Spiegel einmal an (Leerlauf = 1 atomarer Load). */
    {
        PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
        if (act != NULL)
            pl_ps_sync_params(s, act, &s->activeSeenGen, 0);
        if (s->fading != NULL)
            pl_ps_sync_params(s, s->fading, &s->fadingSeenGen, 0);
        if (act != NULL) {
            int v;
            /* Beatbox-Modus nur live setzen, solange beide Seiten AN sind
             * (Nativ <-> NN); Aus <-> An laeuft ueber Rebuild/Crossfade. */
            {
                const int bbDesired =
                    PL_POLY_LOAD_RLX(&s->beatboxBypass);
                if (bbDesired != 0
                    && pl_poly_engine_get_beatbox_bypass(act) != 0)
                    pl_poly_engine_set_beatbox_bypass(act, bbDesired);
            }
            /* WP-46 S5: externen Faktor-Override einmal pro Block anwenden
             * (auch eine gerade aktivierte neue Engine erbt den Spiegel). */
            for (v = 0; v < PL_MAX_VOICES; v++)
                pl_poly_engine_set_voice_factor_override(act, v,
                    PL_POLY_LOAD_RLX(&s->liveMirror.ovrFactor[v]),
                    PL_POLY_LOAD_RLX(&s->liveMirror.ovrValid[v]));
        }
    }

    /* (1) Priming/Aktivierung nur, wenn kein Fade laeuft.
     *     - Priming wird ueber mehrere Callbacks verteilt (max. maxBlock
     *       Samples je Callback); die alte Engine bleibt bis zum Ende allein
     *       hoerbar.
     *     - Aktivierung (active_fft + gemeldete Latenz) und Crossfade-Start
     *       erfolgen ERST, wenn primeRemaining == 0 ist. */
    if (s->fading == NULL) {
        /* (1a) Neue Instanz aus pending uebernehmen und Priming beginnen. */
        if (s->priming == NULL) {
            PL_PolyEngine* pend =
                atomic_load_explicit(&s->pending, memory_order_acquire);
            if (pend != NULL) {
                int pf = atomic_load_explicit(&s->pendingFft, memory_order_relaxed);
                int po = atomic_load_explicit(&s->pendingOsamp, memory_order_relaxed);
                int pm = atomic_load_explicit(&s->pendingMotor, memory_order_relaxed);
                atomic_store_explicit(&s->pending, NULL, memory_order_relaxed);
                begin_priming(s, pend, pf, po, pm);
                /* Aktuelle Spiegel vor dem Primer uebernehmen. */
                pl_ps_sync_params(s, pend, &s->primingSeenGen, 1);
            }
        }
        /* (1b) Catch-Up-Priming mit 2x-Block-Budget: in jedem Callback bis zu
         * 2 Haeppchen a maxBlock. Die Echtzeit rueckt um nSamples vor, der
         * Cursor um bis zu 2*nSamples -> Rueckstand schrumpft bis exakt 0. */
        if (s->priming != NULL) {
            const int unit = (nSamples < s->maxBlock) ? nSamples : s->maxBlock;
            int total = 0;
            int got;
            got = prime_step(s, unit);
            total += got;
            if (got == unit) {
                got = prime_step(s, unit);
                total += got;
            }
            atomic_store_explicit(&s->lastPrimeChunk, total,
                                  memory_order_relaxed);
            if (s->primeCursorAbs >= s->histAbs) {
                /* Priming lueckenlos bis zur Gegenwart -> aktivieren. */
                PL_PolyEngine* ne = s->priming;
                PL_PolyEngine* oldActive = PL_POLY_ACTIVE_LOAD(s);
                uint32_t prevGen = s->activeSeenGen;
                s->priming = NULL;
                atomic_store_explicit(&s->activeFft, s->primingFft,
                                      memory_order_release);
                atomic_store_explicit(&s->activeOsamp, s->primingOsamp,
                                      memory_order_release);
                atomic_store_explicit(&s->activeMotor, s->primingMotor,
                                      memory_order_release);
                atomic_store_explicit(&s->activeBeatboxBypass,
                                      s->primingBeatboxBypass,
                                      memory_order_release);
                atomic_store_explicit(&s->activeFormantLookahead,
                    pl_poly_engine_get_formant_lookahead(ne) ? 1 : 0,
                    memory_order_release);
                s->fading     = oldActive;
                s->fadingSeenGen = prevGen;
                s->fadeLen    = s->fadeSamples;
                s->fadePos    = 0;
                atomic_store_explicit(&s->fadingFlag, 1,
                                      memory_order_release);
                pl_ps_sync_params(s, ne, &s->activeSeenGen, 1);
                pl_poly_engine_set_detected_f0(ne,
                    PL_POLY_LOAD_RLX(&s->detF0),
                    PL_POLY_LOAD_RLX(&s->detVoiced));
                atomic_store_explicit(&s->cachedLatency,
                    pl_poly_engine_get_latency(ne), memory_order_release);
                /* WP-32b: neue Engine mit Release veroeffentlichen. */
                PL_POLY_ACTIVE_STORE(s, ne);
            }
        }
    }

    /* (2) Roh-Eingang in die Historie (VOR einem In-Place-Write). */
    hist_push(s, in, nCh, nSamples);

    /* (3) Verarbeitung. */
    if (s->fading == NULL) {
        PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
        swap_forward_dry_override(act, dryOv, dryOvLen, 0, nSamples);
        pl_poly_engine_process(act, in, out, nCh, nSamples);
        /* WP-100: Nur im Unison-Betrieb den Clone-Spiegel nachziehen; in
         * Off (1x) bleibt das Bestandsverhalten unveraendert. */
        if (PL_POLY_LOAD_RLX(&s->liveMirror.unisonMode) != PL_UNISON_OFF)
            pl_ps_sync_voice_mirror(s, act);
        pl_ps_diag_publish(s);
        return;
    }

    pos = 0;
    while (pos < nSamples) {
        int n = nSamples - pos;
        int i;
        const float* inSeg[PL_MAX_CHANNELS];
        float* aOut[PL_MAX_CHANNELS];
        float* bOut[PL_MAX_CHANNELS];

        if (n > s->maxBlock)
            n = s->maxBlock;

        for (ch = 0; ch < nCh; ch++) {
            inSeg[ch] = (in[ch] != NULL) ? in[ch] + pos : NULL;
            aOut[ch]  = s->scratchA[ch];
            bOut[ch]  = s->scratchB[ch];
        }
        /* Beide Engines verarbeiten das Segment (in-place-sicher, da in die
           Scratch-Puffer geschrieben wird und `in` noch roh ist). */
        {
            PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
            swap_forward_dry_override(act, dryOv, dryOvLen, pos, n);
            pl_poly_engine_process(act, inSeg, aOut, nCh, n);
        }
        swap_forward_dry_override(s->fading, dryOv, dryOvLen, pos, n);
        pl_poly_engine_process(s->fading, inSeg, bOut, nCh, n);

        for (i = 0; i < n; i++) {
            float t = (float)s->fadePos / (float)s->fadeLen;
            float sm;
            if (t > 1.0f) t = 1.0f;
            sm = t * t * (3.0f - 2.0f * t);          /* smoothstep */
            for (ch = 0; ch < nCh; ch++) {
                if (out[ch] != NULL)
                    out[ch][pos + i] = s->scratchA[ch][i] * sm
                                     + s->scratchB[ch][i] * (1.0f - sm);
            }
            if (s->fadePos < s->fadeLen)
                s->fadePos++;
        }
        pos += n;

        if (s->fadePos >= s->fadeLen) {
            /* Fade fertig: alte Engine in den lock-freien Retired-Ring legen
             * (Freigabe ausschliesslich im Message-Thread). */
            {
                const uint32_t head = atomic_load_explicit(
                    &s->retiredHead, memory_order_relaxed);
                atomic_store_explicit(
                    &s->retiredRing[head & (PL_SWAP_RETIRED_CAP - 1u)],
                    s->fading, memory_order_release);
                atomic_store_explicit(&s->retiredHead, head + 1u,
                                      memory_order_release);
            }
            s->fading = NULL;
            atomic_store_explicit(&s->fadingFlag, 0, memory_order_release);

            /* Rest des Blocks direkt mit der neuen Engine. */
            if (pos < nSamples) {
                const float* remIn[PL_MAX_CHANNELS];
                float* remOut[PL_MAX_CHANNELS];
                for (ch = 0; ch < nCh; ch++) {
                    remIn[ch]  = (in[ch] != NULL) ? in[ch] + pos : NULL;
                    remOut[ch] = (out[ch] != NULL) ? out[ch] + pos : NULL;
                }
                {
                    PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
                    swap_forward_dry_override(act, dryOv, dryOvLen, pos,
                                              nSamples - pos);
                    pl_poly_engine_process(act, remIn, remOut, nCh,
                                           nSamples - pos);
                }
            }
            if (PL_POLY_LOAD_RLX(&s->liveMirror.unisonMode) != PL_UNISON_OFF) {
                PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
                pl_ps_sync_voice_mirror(s, act);
            }
            pl_ps_diag_publish(s);
            return;
        }
    }
    if (PL_POLY_LOAD_RLX(&s->liveMirror.unisonMode) != PL_UNISON_OFF) {
        PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
        pl_ps_sync_voice_mirror(s, act);
    }
    pl_ps_diag_publish(s);
}

