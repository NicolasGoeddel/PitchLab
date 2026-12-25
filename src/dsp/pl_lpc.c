/*
 * PitchLab - LPC per-voice lifecycle, parameters, tracking & diagnostics
 * (WP-121 Stage 3 split from monolithic pl_lpc.c).
 */

#include "pl_lpc_internal.h"

static void lpc_free_unshared_hist(PL_Lpc* l)
{
    if (l == NULL)
        return;
    free(l->aHist);
    free(l->kHist);
    free(l->rmsHist);
    free(l->rmsBurstHist);
    free(l->kValidHist);
    free(l->histTime);
    l->aHist = NULL;
    l->kHist = NULL;
    l->rmsHist = NULL;
    l->rmsBurstHist = NULL;
    l->kValidHist = NULL;
    l->histTime = NULL;
    pl_lpc_i_ceps_destroy(&l->ceps);
}

static int lpc_alloc_unshared_hist(PL_Lpc* l)
{
    if (l == NULL)
        return 0;
    if (l->aHist != NULL && l->kHist != NULL && l->rmsHist != NULL
        && l->rmsBurstHist != NULL && l->kValidHist != NULL
        && l->histTime != NULL) {
        return pl_lpc_i_ceps_ensure(&l->ceps, l->sampleRate);
    }
    lpc_free_unshared_hist(l);
    l->aHist = (double (*)[PL_LPC_ORDER + 1])calloc(
        PL_LPC_HISTORY, sizeof(*l->aHist));
    l->kHist = (double (*)[PL_LPC_ORDER + 1])calloc(
        PL_LPC_HISTORY, sizeof(*l->kHist));
    l->rmsHist = (double*)calloc(PL_LPC_HISTORY, sizeof(double));
    l->rmsBurstHist = (double*)calloc(PL_LPC_HISTORY, sizeof(double));
    l->kValidHist = (unsigned char*)calloc(PL_LPC_HISTORY, sizeof(unsigned char));
    l->histTime = (long long*)calloc(PL_LPC_HISTORY, sizeof(long long));
    if (l->aHist == NULL || l->kHist == NULL || l->rmsHist == NULL
        || l->rmsBurstHist == NULL || l->kValidHist == NULL
        || l->histTime == NULL) {
        lpc_free_unshared_hist(l);
        return 0;
    }
    if (!pl_lpc_i_ceps_ensure(&l->ceps, l->sampleRate)) {
        lpc_free_unshared_hist(l);
        return 0;
    }
    return 1;
}

/* C3: gibt alle SR-skalierten Arbeitspuffer frei (auch bei prepare-Fehler). */
static void lpc_free_buffers(PL_Lpc* l)
{
    int ch;
    if (l == NULL)
        return;
    for (ch = 0; ch < 2; ++ch) {
        free(l->win[ch]);        l->win[ch] = NULL;
        free(l->synBuf[ch]);     l->synBuf[ch] = NULL;
        free(l->irHist[ch]);     l->irHist[ch] = NULL;
    }
    free(l->tmp);           l->tmp = NULL;
    free(l->hamming);       l->hamming = NULL;
    free(l->hammingShort0); l->hammingShort0 = NULL;
    free(l->hammingShortLA); l->hammingShortLA = NULL;
    free(l->ir);            l->ir = NULL;
    free(l->irScratch);     l->irScratch = NULL;
    free(l->warpTd);        l->warpTd = NULL;
    free(l->warpFd);        l->warpFd = NULL;
    free(l->warpSpec);      l->warpSpec = NULL;
    pl_rfft_destroy(&l->warpRfft);
}

PL_Lpc* pl_lpc_create(int channels, double sampleRate, int maxBlock)
{
    PL_Lpc* l = (PL_Lpc*)calloc(1, sizeof(*l));
    if (l == NULL)
        return NULL;
    if (!pl_lpc_prepare(l, sampleRate, channels, maxBlock)) {
        free(l);
        return NULL;
    }
    return l;
}

void pl_lpc_destroy(PL_Lpc** lp)
{
    if (lp == NULL || *lp == NULL)
        return;
    lpc_free_unshared_hist(*lp);
    lpc_free_buffers(*lp);
    free(*lp);
    *lp = NULL;
}

int pl_lpc_prepare(PL_Lpc* l, double sampleRate, int channels, int maxBlock)
{
    int ch;
    int scale, winLen, shortWin, updSamples, irTaps, irScratch;
    int warpN, warpN2;

    if (l == NULL)
        return 0;

    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    channels = pl_lpc_i_clamp_int(channels, 1, 2);
    scale = pl_lpc_i_sr_scale(sampleRate);
    winLen = PL_LPC_WIN_SAMPLES * scale;
    shortWin = PL_LPC_CEPS_SHORT_WIN * scale;
    updSamples = PL_LPC_UPDATE_SAMPLES * scale;
    irTaps = PL_LPC_IR_TAPS * scale;
    irScratch = PL_LPC_IR_SCRATCH * scale;
    warpN = PL_LPC_WARP_FFT_N * scale;
    warpN2 = warpN / 2;
    if (maxBlock <= 0)
        maxBlock = updSamples;

    lpc_free_buffers(l);

    l->sampleRate = sampleRate;
    l->preAlpha = pl_lpc_preemphasis_alpha(sampleRate);
    l->nChannels  = channels;
    l->maxBlock   = maxBlock;
    l->delay      = 0;
    l->srScale = scale;
    l->winLen = winLen;
    l->shortWin = shortWin;
    l->updSamples = updSamples;
    l->irTaps = irTaps;
    l->irScratchLen = irScratch;
    l->warpFftN = warpN;
    l->warpFftN2 = warpN2;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_init(&l->nn, sampleRate, PL_FNN_SMOOTH_MS);
    pl_formant_nn_set_model(&l->nn, l->nnModel);
#endif
    /* WP-62-Rest: Ordnung ist ein Parameter und ueberlebt reset(); nur ein
     * ungueltiger/ungesetzter Wert wird auf die Maximalordnung gesetzt. */
    if (l->order < 4 || l->order > PL_LPC_ORDER)
        l->order = PL_LPC_ORDER;
    /* WP-62: Default ist Formant-Erhalt (Huelle bleibt stehen). Der Wert
     * ueberlebt pl_lpc_reset(), weil er ein Parameter ist, kein Zustand. */
    l->formantShift = 1.0;
    /* WP-101: Praegestaerke ist ebenfalls ein Parameter (Default 100 %) und
     * ueberlebt pl_lpc_reset(). */
    l->formantMix = 1.0;
    /* WP-98: Parameter, kein Zustand -> ueberlebt pl_lpc_reset(). */
    l->formantScale = 1.0;
    /* WP-75: NN-Variante ist ein Parameter, kein Zustand; Default aus. */
    l->nnEnabled = 0;
    l->cepstrumEnabled = 0;
    l->nnModel = 0;

    if (l->shared == NULL && !lpc_alloc_unshared_hist(l)) {
        l->prepared = 0;
        return 0;
    }

    for (ch = 0; ch < channels; ++ch) {
        l->win[ch] = (float*)calloc((size_t)winLen, sizeof(float));
        l->synBuf[ch] = (double*)calloc((size_t)maxBlock, sizeof(double));
    }
    l->tmp = (double*)calloc((size_t)winLen, sizeof(double));
    l->hamming = (double*)calloc((size_t)winLen, sizeof(double));
    l->hammingShort0 = (double*)calloc((size_t)winLen, sizeof(double));
    l->hammingShortLA = (double*)calloc((size_t)winLen, sizeof(double));
    l->ir = (double*)calloc((size_t)irTaps, sizeof(double));
    l->irHist[0] = (double*)calloc((size_t)(2 * irTaps), sizeof(double));
    l->irHist[1] = (double*)calloc((size_t)(2 * irTaps), sizeof(double));
    l->irScratch = (double*)calloc((size_t)irScratch, sizeof(double));
    l->warpTd = (float*)calloc((size_t)warpN, sizeof(float));
    l->warpFd = (float_complex*)calloc((size_t)(warpN2 + 1),
                                       sizeof(float_complex));
    l->warpSpec = (float*)calloc((size_t)(warpN2 + 1), sizeof(float));
    if (l->win[0] == NULL || l->synBuf[0] == NULL
        || l->tmp == NULL || l->hamming == NULL
        || l->hammingShort0 == NULL || l->hammingShortLA == NULL
        || l->ir == NULL || l->irHist[0] == NULL || l->irHist[1] == NULL
        || l->irScratch == NULL || l->warpTd == NULL || l->warpFd == NULL
        || l->warpSpec == NULL) {
        lpc_free_buffers(l);
        lpc_free_unshared_hist(l);
        l->prepared = 0;
        return 0;
    }
    if (!pl_rfft_create(&l->warpRfft, warpN))
        l->warpRfft = NULL;
    pl_lpc_i_fill_hamming(l->hamming, winLen);
    pl_lpc_i_fill_window_right(l->hammingShort0, winLen, shortWin, 0.75);
    pl_lpc_i_fill_window_right(l->hammingShortLA, winLen, shortWin, 0.68);

    l->prepared = 1;
    pl_lpc_reset(l);
    return 1;
}

void pl_lpc_reset(PL_Lpc* l)
{
    int ch, i;

    if (l == NULL || !l->prepared)
        return;

    for (ch = 0; ch < 2; ++ch) {
        if (l->win[ch] != NULL)
            memset(l->win[ch], 0, (size_t)l->winLen * sizeof(float));
        memset(l->invState[ch], 0, sizeof(l->invState[ch]));
        memset(l->fwdState[ch], 0, sizeof(l->fwdState[ch]));
        l->invPos[ch] = 0;
        l->fwdPos[ch] = 0;
        l->preState[ch] = 0.0;
        l->deState[ch]  = 0.0;
    }
    l->rmsIn     = 0.0;
    l->rmsInBurst = 0.0;
    l->rmsInPrev = 0.0;
    l->rmsInPeak = 0.0;
    l->rmsOut    = 0.0;
    l->gainCur   = 1.0;
    l->burstGain = 1.0;
    l->accOut    = 0.0;
    l->coldLeft      = (int)(0.250 * l->sampleRate);
    l->onsetHoldLeft = (int)(0.030 * l->sampleRate);
    l->gainActive    = 0;
    l->factor  = 1.0;
    l->gamma    = 1.0;
    l->gammaCur = 1.0;
    l->bweGain  = 1.0;
    /* WP-99e: Warp-Glaettung und Quell-f0 sind Zustand, kein Parameter. */
    l->sourceF0Hz  = 0.0;
    l->kWarpValid  = 0;
    l->warpGainCur = 1.0;
    memset(l->kWarpCur, 0, sizeof(l->kWarpCur));
    /* WP-101: formantMix ist ein Parameter (wie formantShift) und wird hier
     * NICHT zurueckgesetzt. Der Glaettungszustand folgt dem Parameter. */
    l->mixCur = l->formantMix;
    if (!isfinite(l->mixCur))
        l->mixCur = 1.0;
    else if (l->mixCur < 0.0)
        l->mixCur = 0.0;
    else if (l->mixCur > 1.0)
        l->mixCur = 1.0;
    l->coefIdx  = -1;
    l->sharedCoefIdx = -1;
    for (i = 0; i <= PL_LPC_ORDER; ++i)
        l->kCur[i] = 0.0;
    l->kValid = 0;
    l->kOnsetBoostLeft = 0;
    l->rmsPrevBlock = 0.0;
    l->wasQuiet = 1;
    l->wasDeepSilence = 1;
    l->snapNextEst = 0;
    l->blockRmsCur = 0.0;
    l->onsetAge = -1;
    l->nnVoiced = 1;
    l->nnBlend  = 1.0;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_reset(&l->nn);
    memset(l->nnOutK, 0, sizeof(l->nnOutK));
#endif
    /* formantShift ist ein Parameter und wird hier NICHT zurueckgesetzt. */
    /* WP-66: Tracking-Hochpass aus, Koeffizienten und Zustand zuruecksetzen. */
    l->trackHz  = 0.0;
    l->trackCur = 0.0;
    l->trackMix = 0.0;
    l->trackMixTarget = 0.0;
    l->tb0 = l->tb1 = l->tb2 = l->ta1 = l->ta2 = 0.0;
    for (i = 0; i < 2; ++i) {
        l->trX1[i] = l->trX2[i] = 0.0;
        l->trY1[i] = l->trY2[i] = 0.0;
    }
    if (l->ir != NULL && l->irTaps > 0) {
        memset(l->ir, 0, (size_t)l->irTaps * sizeof(double));
        l->ir[0] = 1.0;
    }
    l->irPos = 0;
    for (i = 0; i < 2; ++i) {
        if (l->irHist[i] != NULL && l->irTaps > 0)
            memset(l->irHist[i], 0,
                   (size_t)(2 * l->irTaps) * sizeof(double));
    }
    if (l->aHist != NULL && l->kHist != NULL && l->rmsHist != NULL
        && l->rmsBurstHist != NULL && l->kValidHist != NULL
        && l->histTime != NULL) {
        for (i = 0; i < PL_LPC_HISTORY; ++i) {
            pl_lpc_i_identity(l->aHist[i]);
            pl_lpc_i_identity(l->kHist[i]);
            l->rmsHist[i] = 0.0;
            l->rmsBurstHist[i] = 0.0;
            l->kValidHist[i] = 0;
            l->histTime[i] = -1;
        }
    }
    pl_lpc_i_identity(l->aCur);
    l->histPos    = 0;
    l->winPos     = 0;
    l->winFill    = 0;
    l->tAbs       = 0;
    /* Fix (WP-48): echter Vorlauf. Die erste Schaetzung erst, nachdem das
     * Analysefenster vollstaendig gefuellt ist (ein voller Durchlauf von
     * PL_LPC_WIN_SAMPLES), nicht schon nach 256 Samples. Die Autokorrelation
     * prueft zusaetzlich winFill (Guertel und Hosentraeger). */
    l->updLeft    = l->winLen;
    l->lastActive = 0;
    l->extF0Hz = 0.0;
    l->extVoiced = 0;
    l->extF0Valid = 0;
    pl_lpc_i_ceps_reset(l->ceps);
}

void pl_lpc_set_delay(PL_Lpc* l, int delaySamples)
{
    if (l == NULL)
        return;
    if (delaySamples < 0)
        delaySamples = 0;
    l->delay = delaySamples;
}

int pl_lpc_get_delay(const PL_Lpc* l)
{
    return (l != NULL) ? l->delay : 0;
}

void pl_lpc_attach_shared(PL_Lpc* l, PL_LpcShared* shared)
{
    if (l == NULL)
        return;
    l->shared = shared;
    l->sharedCoefIdx = -1;
    if (shared != NULL) {
        l->delay = shared->delay;
        /* Gemeinsame Stimmen brauchen keine eigene 256-Frame-Historie (~2 MiB je Pool gespart). */
        lpc_free_unshared_hist(l);
    } else if (l->prepared) {
        (void)lpc_alloc_unshared_hist(l);
    }
}

/* WP-62-Rest: wirksame Ordnung. Nur Schleifengrenzen aendern sich, die Puffer
 * bleiben auf PL_LPC_ORDER dimensioniert (keine Allokation, kein Umbau). */
void pl_lpc_set_order(PL_Lpc* l, int order)
{
    if (l == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    l->order = order;
}

int pl_lpc_get_order(const PL_Lpc* l)
{
    return (l != NULL) ? l->order : PL_LPC_ORDER;
}

int pl_lpc_last_active(const PL_Lpc* l)
{
    if (l == NULL)
        return 0;
    if (l->shared != NULL)
        return pl_lpc_shared_last_active(l->shared);
    return l->lastActive;
}

int pl_lpc_window_full(const PL_Lpc* l)
{
    if (l == NULL)
        return 0;
    if (l->shared != NULL)
        return pl_lpc_shared_window_full(l->shared);
    return (l->winFill >= l->winLen) ? 1 : 0;
}

/* WP-99e: Bandwidth Expansion jetzt SYMMETRISCH und hochtonabhaengig.
 *
 * Vorher galt g = 1 - 0.02*(factor-1): Bei Down-Pitch (factor < 1) wurde g
 * auf 1.0 geklemmt, also NULL Daempfung - genau dort entstehen bei hoher
 * Quell-f0 Nadelpole (gemessen: Synthese-Gipfel +51..+63 dB), die beim
 * Durchsweepen der Harmonischen instabil werden. Jetzt zaehlen beide
 * Richtungen (|log2(factor)|) und zusaetzlich ein flacher Formant-Warp als
 * Daempfungsgrund, plus ein kleiner Hochton-Zuschlag: Quellstimmen ueber
 * 220 Hz klingen mit deutlich schmaleren Polen, dort liegt der Gipfel am
 * hoechsten. Bei factor == 1 und neutralem Warp bleibt g exakt 1.0, damit
 * die inverse Kette bit-gleich bleibt (lpc_inverse_test). */
static void lpc_update_gamma(PL_Lpc* l)
{
    double g;
    const double shiftOct = fabs(log2(l->factor));
    const double warpOct  = (l->formantScale > 0.0)
                            ? fabs(log2(l->formantScale)) : 0.0;
    double f0Bonus = 0.0;

    if (l->sourceF0Hz > 220.0) {
        double t = (l->sourceF0Hz - 220.0) / 380.0;
        if (t > 1.0)
            t = 1.0;
        f0Bonus = 0.012 * t;
    }

    if (l->cepstrumEnabled) {
        /* WP-103: Cepstrum-Lifterung beseitigt Nadelpole bereits in der
         * Analyse -> nur sanftes Sicherheits-gamma (kein globales Aufweiten
         * der Vokal-Taeler und oberen Hoehen). */
        g = (shiftOct > 0.01 || warpOct > 0.001) ? PL_LPC_CEPS_GAMMA : 1.0;
    } else if (shiftOct <= 0.05 && (warpOct <= 0.001 || f0Bonus <= 0.0)) {
        /* WP-104: Totband bis +-60 ct. Natuerliches Vibrato (z. B. 392 Hz
         * +-55 ct @ 6 Hz um Unisono) kreuzte die alte 12-ct-Schwelle 12x pro
         * Sekunde und liess die Pol-Daempfung im Vibrato-Takt pumpen. */
        g = PL_LPC_BWE_BASE;
    } else {
        const double shiftEff = (shiftOct > 0.05) ? (shiftOct - 0.05) : 0.0;
        const double actOct = (shiftEff > warpOct) ? shiftEff : warpOct;
        double ramp = actOct / 0.14;

        if (ramp < 0.0)
            ramp = 0.0;
        if (ramp > 1.0)
            ramp = 1.0;
        g = PL_LPC_BWE_BASE - (0.008 + f0Bonus) * ramp - 0.012 * shiftOct;
    }
    if (g > 1.0)
        g = 1.0;
    if (g < PL_LPC_BWE_MIN)
        g = PL_LPC_BWE_MIN;
    l->gamma = g;
}

void pl_lpc_set_factor(PL_Lpc* l, double factor)
{
    if (l == NULL)
        return;
    if (!(factor > 0.0) || !isfinite(factor))
        factor = 1.0;
    l->factor = factor;
    /* WP-68/WP-99e: Bandwidth Expansion wirkt IMMER - auch ohne
     * Pitch-Verschiebung: Die LPC-Analyse bildet bei gehaltenen Vokalen mit
     * Atem-/Rauschanteil sehr scharfe Pole aus, und die springen von Block zu
     * Block (gemessen: Koeffizienten-Jitter 0,053 bei 2 % Rauschen gegen
     * 0,0003 ohne). Die Ziel-Daempfung folgt jetzt symmetrisch aus |log2| von
     * Pitch-Faktor und Formant-Warp (lpc_update_gamma). */
    lpc_update_gamma(l);
}

void pl_lpc_set_formant_shift(PL_Lpc* l, double ratio)
{
    if (l == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    l->formantShift = ratio;
}

double pl_lpc_get_formant_shift(const PL_Lpc* l)
{
    return (l != NULL) ? l->formantShift : 1.0;
}

void pl_lpc_set_formant_scale(PL_Lpc* l, double scale)
{
    if (l == NULL)
        return;
    if (!isfinite(scale))
        scale = 1.0;
    if (scale < 0.5) scale = 0.5;
    if (scale > 2.0) scale = 2.0;
    l->formantScale = scale;
    /* WP-99e: Warp weitet die Huellkurve und damit die Pole -> Daempfung
     * mitfuehren. */
    lpc_update_gamma(l);
}

double pl_lpc_get_formant_scale(const PL_Lpc* l)
{
    return (l != NULL) ? l->formantScale : 1.0;
}

double pl_lpc_get_burst_gain(const PL_Lpc* l)
{
    if (l == NULL)
        return 1.0;
    if (!isfinite(l->burstGain))
        return 1.0;
    if (l->burstGain < 0.02)
        return 0.02;
    if (l->burstGain > 1.0)
        return 1.0;
    return l->burstGain;
}

/* ---- WP-70a: Praegestaerke der Formant-Stufe --------------------------- */
void pl_lpc_set_formant_mix(PL_Lpc* l, double mix)
{
    if (l == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0;
    if (mix < 0.0) mix = 0.0;
    if (mix > 1.0) mix = 1.0;
    l->formantMix = mix;
}

double pl_lpc_get_formant_mix(const PL_Lpc* l)
{
    return (l != NULL) ? l->formantMix : 1.0;
}

/* WP-101: Hyperbolische Kennlinie fuer Formant Depth. Exakte Endpunkte. */
double pl_lpc_mix_curve(double mix)
{
    if (!isfinite(mix) || mix >= 1.0)
        return 1.0;
    if (mix <= 0.0)
        return 0.0;
    return mix / (mix + PL_LPC_MIX_CURVE_ALPHA * (1.0 - mix));
}

void pl_lpc_set_nn_enabled(PL_Lpc* l, int enabled)
{
    if (l == NULL)
        return;
    if (enabled != 0 && l->sampleRate > PL_FNN_MAX_SAFE_SR) {
        /* C3: NN nur <= 48 kHz; bei hoeheren Raten Cepstrum-Fallback. */
        l->nnEnabled = 0;
        l->cepstrumEnabled = 1;
        lpc_update_gamma(l);
        return;
    }
    l->nnEnabled = (enabled != 0) ? 1 : 0;
}

int pl_lpc_get_nn_enabled(const PL_Lpc* l)
{
    return (l != NULL) ? l->nnEnabled : 0;
}

void pl_lpc_set_cepstrum_enabled(PL_Lpc* l, int enabled)
{
    if (l == NULL)
        return;
    l->cepstrumEnabled = (enabled != 0) ? 1 : 0;
    lpc_update_gamma(l);
}

int pl_lpc_get_cepstrum_enabled(const PL_Lpc* l)
{
    return (l != NULL) ? l->cepstrumEnabled : 0;
}


void pl_lpc_set_lookahead_enabled(PL_Lpc* l, int enabled)
{
    if (l == NULL)
        return;
    l->lookaheadEnabled = (enabled != 0) ? 1 : 0;
}

int pl_lpc_get_lookahead_enabled(const PL_Lpc* l)
{
    return (l != NULL) ? l->lookaheadEnabled : 0;
}


void pl_lpc_set_source_f0(PL_Lpc* l, double f0Hz, int voiced)
{
    if (l == NULL)
        return;
    l->extF0Hz    = (isfinite(f0Hz) && f0Hz > 0.0) ? f0Hz : 0.0;
    l->extVoiced  = (voiced != 0) ? 1 : 0;
    l->extF0Valid = 1;
}

void pl_lpc_set_nn_model(PL_Lpc* l, int modelIndex)
{
    if (l == NULL)
        return;
    l->nnModel = (modelIndex > 0) ? modelIndex : 0;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_set_model(&l->nn, l->nnModel);
#endif
}

int pl_lpc_get_nn_model(const PL_Lpc* l)
{
    return (l != NULL) ? l->nnModel : 0;
}

void pl_lpc_set_nn_voiced(PL_Lpc* l, int voiced)
{
    if (l == NULL)
        return;
    l->nnVoiced = (voiced != 0) ? 1 : 0;
}
/* WP-75: Die faktorabhaengige Absenkung der Praegestaerke (WP-70b,
 * pl_lpc_auto_amount) ist ersatzlos entfernt. Sie wirkte im EXPONENTEN der
 * Koeffizienten (a_k *= (gamma*mix)^k) und schaltete das Whitening bei Faktor
 * 2 praktisch ab: mit mix = 0,75 blieb bei k = 10 nur 0,046, das Residuum war
 * wieder das Original und die Formanten wanderten mit der Tonhoehe (gemessen:
 * Formant 700 Hz lag 21 dB unter dem mitgewanderten Peak, ohne Absenkung
 * 12 dB darueber). Die Praegestaerke kommt jetzt starr von aussen
 * (formantMix, Default 1.0). */


/* ---- Tracking-Hochpass (WP-66) ----------------------------------------- */
void pl_lpc_set_tracking_f0(PL_Lpc* l, double f0OutHz)
{
    if (l == NULL)
        return;
    if (!isfinite(f0OutHz) || f0OutHz <= 0.0) {
        l->trackHz = 0.0;
        l->sourceF0Hz = 0.0;
        lpc_update_gamma(l);
        return;
    }
    l->trackHz = PL_LPC_TRACK_RATIO * f0OutHz;
    /* WP-99e: Quell-f0 (vor dem Pitch-Shift) fuer den Hochton-Zuschlag der
     * Bandwidth Expansion. */
    l->sourceF0Hz = (l->factor > 0.05) ? (f0OutHz / l->factor) : 0.0;
    lpc_update_gamma(l);
}

/* Koeffizienten nur bei relevanter Aenderung neu rechnen (spart cos/sin und
 * vermeidet Koeffizientenspruenge bei minimalem Frequenz-Zittern).
 * Paket D.2: Statt den Hochpass an |log2(factor)| == 0.03 hart aus-/einzuschalten
 * (was bei Vibrato um Faktor 1.0 einen 90-Grad-Phasensprung + eingefrorenen
 * Biquad-Zustand als dumpfes Ploppen erzeugte), bleibt der Biquad durchgehend
 * warm und wird ueber trackMixTarget [0.015 .. 0.060] in 20 ms weich geblendet. */
void pl_lpc_i_update_tracking(PL_Lpc* l)
{
    double fc = l->trackHz;
    double dLog, w0, cw, sw, alpha, a0;

    if (fc > 0.40 * l->sampleRate)
        fc = 0.40 * l->sampleRate;
    if (fc < 20.0)
        fc = 0.0;                       /* aus */

    if (fc == 0.0) {
        l->trackMixTarget = 0.0;
        l->trackCur = 0.0;
        return;
    }

    dLog = fabs(log2((l->factor > 0.0 && isfinite(l->factor)) ? l->factor : 1.0));
    if (dLog <= 0.015)
        l->trackMixTarget = 0.0;
    else if (dLog >= 0.060)
        l->trackMixTarget = 1.0;
    else
        l->trackMixTarget = (dLog - 0.015) / 0.045;

    if (l->trackCur > 0.0 && fabs(fc - l->trackCur) < 0.02 * l->trackCur)
        return;

    w0 = 2.0 * PL_LPC_PI * fc / l->sampleRate;
    cw = cos(w0);
    sw = sin(w0);
    alpha = sw / (2.0 * PL_LPC_HP_Q);
    a0 = 1.0 + alpha;
    l->tb0 = (1.0 + cw) * 0.5 / a0;
    l->tb1 = -(1.0 + cw) / a0;
    l->tb2 = (1.0 + cw) * 0.5 / a0;
    l->ta1 = -2.0 * cw / a0;
    l->ta2 = (1.0 - alpha) / a0;
    l->trackCur = fc;
}

int pl_lpc_debug_coefs(const PL_Lpc* l, double* a, int maxOrder)
{
    int n, k;
    if (l == NULL || a == NULL || maxOrder <= 0)
        return 0;
    n = (maxOrder < l->order) ? maxOrder : l->order;
    for (k = 1; k <= n; ++k)
        a[k - 1] = l->aCur[k];
    return n;
}

int pl_lpc_nn_k(const PL_Lpc* l, float* k, int maxK)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    int n, i;

    if (l == NULL || k == NULL || maxK <= 0 || !l->nn.primed)
        return 0;
    n = (maxK < PL_FNN_K_COUNT) ? maxK : PL_FNN_K_COUNT;
    for (i = 0; i < n; ++i)
        k[i] = l->nnOutK[i];
    return n;
#else
    (void)l;
    (void)k;
    (void)maxK;
    return 0;
#endif
}

/* WP-75: geglaetteten k-Vektor der gemeinsamen Analyse auslesen. Aendert
 * keinen Zustand; liefert 0, solange noch keine Schaetzung vorliegt. */
