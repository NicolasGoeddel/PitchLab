/*
 * PitchLab - LPC analyze, spectral formant warping & synthesis
 * (WP-121 Stage 3 split from monolithic pl_lpc.c).
 */

#include "pl_lpc_internal.h"

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
static void lpc_formant_nn_k(PL_Lpc* l, const double* k, double* out,
                             int nSamples)
{
    float kin[PL_FNN_K_COUNT];
    float kout[PL_FNN_K_COUNT];
    double target, tauSec, coef;
    int i;

    /* C3: > 54 kHz automatisch Cepstrum-Fallback (keine 48-kHz-NN-Ausgabe). */
    if (l->sampleRate > PL_FNN_MAX_SAFE_SR) {
        for (i = 0; i <= PL_LPC_ORDER; ++i)
            out[i] = k[i];
        return;
    }
    for (i = 0; i < PL_FNN_K_COUNT; ++i)
        kin[i] = (float)k[i + 1];
    pl_formant_nn_predict(&l->nn, kin, (float)l->factor, nSamples, kout);

    /* Paket D.3 / S.1: Voiced-gegatete Blende (9 ms ein bei voiced fuer
     * klareren Staccato-Einsatz, 35 ms aus bei unvoiced/Stille). */
    target = (l->nnVoiced != 0) ? 1.0 : 0.0;
    tauSec = (target > l->nnBlend) ? 0.009 : 0.035;
    coef = 1.0 - exp(-(double)(nSamples > 0 ? nSamples : 1)
                     / (tauSec * l->sampleRate));
    l->nnBlend += (target - l->nnBlend) * coef;
    if (target == 0.0 && l->nnBlend < 1.0e-5)
        l->nnBlend = 0.0;
    else if (target == 1.0 && l->nnBlend > 1.0 - 1.0e-5)
        l->nnBlend = 1.0;

    for (i = 0; i <= PL_LPC_ORDER; ++i)
        out[i] = k[i];
    for (i = 0; i < PL_FNN_K_COUNT; ++i) {
        const double kb = (1.0 - l->nnBlend) * k[i + 1]
                        + l->nnBlend * (double)kout[i];
        out[i + 1] = kb;
        l->nnOutK[i] = (float)kb;
    }
}
#endif

/* ---- Gemeinsame Fenster-/Autokorrelations-Helfer ----------------------- */

/* Fuellt `tmp` mit dem gefensterten Analyseblock (Ring korrekt umgebrochen)
 * und liefert die Energie. Bit-identisch zur frueheren Inline-Schleife. */

static int lpc_autocorrelation(PL_Lpc* l, int ch)
{
    const double* win = pl_lpc_i_ceps_select_window(
        l->cepstrumEnabled, l->ceps, l->hamming,
        l->hammingShort0, l->hammingShortLA, l->lookaheadEnabled);
    double energy;
    int k;

    /* C4: nChannels == 1 exakt wie bisher; >= 2 einmalige Mono-Summen-Analyse. */
    if (l->nChannels >= 2 && l->win[0] != NULL && l->win[1] != NULL)
        energy = pl_lpc_i_window_fill_mono_sum(l->win[0], l->win[1], win,
                                          l->winPos, l->winLen, l->tmp);
    else
        energy = pl_lpc_i_window_fill(l->win[ch], win, l->winPos, l->winLen, l->tmp);

    if (!(energy > 1.0e-9) || l->winFill < l->winLen) {
        for (k = 0; k <= PL_LPC_ORDER; ++k)
            l->acf[k] = 0.0;
        return 0;
    }

    /* WP-75: kein Lag-Window mehr - siehe Begruendung bei PL_LPC_WNC. */
    pl_lpc_i_autocorr_tail(l->order, l->acf, l->cepstrumEnabled, l->ceps,
                      l->sampleRate, l->tmp,
                      (l->factor < 0.995) ? 1 : 0, l->winLen,
                      l->extF0Valid, l->extF0Hz, l->extVoiced);
    return 1;
}

/* ---- Koeffizientensatz mit Zeitstempel ablegen ------------------------- */
static void lpc_store_coefs(PL_Lpc* l, const double* a, const double* k,
                            int kValid, double rmsIn)
{
    const int pos = l->histPos;
    if (l->aHist == NULL || l->kHist == NULL || l->rmsHist == NULL
        || l->rmsBurstHist == NULL || l->kValidHist == NULL
        || l->histTime == NULL)
        return;
    memcpy(l->aHist[pos], a, sizeof(double) * (PL_LPC_ORDER + 1));
    memcpy(l->kHist[pos], k, sizeof(double) * (PL_LPC_ORDER + 1));
    l->rmsHist[pos] = rmsIn;
    l->rmsBurstHist[pos] = l->rmsInBurst;
    l->kValidHist[pos] = (unsigned char)(kValid ? 1 : 0);
    l->histTime[pos] = l->tAbs;
    l->histPos = (pos + 1) % PL_LPC_HISTORY;
}

/* ---- Koeffizientensatz zur Zeit (tAbs - delay), Cursor-basiert --------- */

/* Gemeinsamer Cursor-Lauf ueber einen Zeitstempel-Ring. Bit-identisch zur
 * frueheren Kopie in lpc_sync_coefs und lpc_sync_coefs_shared. */
int pl_lpc_i_sync_history_cursor(const long long* histTime, int histPos,
                                   int* cursor, long long want)
{
    if (*cursor < 0) {
        long long bestAge = -1;
        int best = -1;
        int i;

        for (i = 0; i < PL_LPC_HISTORY; ++i) {
            if (histTime[i] > 0 && histTime[i] <= want) {
                const long long age = want - histTime[i];
                if (best < 0 || age < bestAge) {
                    bestAge = age;
                    best = i;
                }
            }
        }
        *cursor = (best >= 0)
            ? best
            : (histPos + PL_LPC_HISTORY - 1) % PL_LPC_HISTORY;
        return 1;
    }

    for (;;) {
        const int next = (*cursor + 1) % PL_LPC_HISTORY;
        if (next == histPos)            /* Ring zu Ende: kein neuerer Satz    */
            break;
        if (histTime[next] <= 0 || histTime[next] > want)
            break;
        *cursor = next;
        return 1;
    }
    return 0;
}

static int lpc_sync_coefs(PL_Lpc* l, long long want)
{
    if (l->histTime == NULL)
        return 0;
    return pl_lpc_i_sync_history_cursor(l->histTime, l->histPos, &l->coefIdx,
                                   want);
}

/* Aktiven Satz in `aOut` uebernehmen. */
void pl_lpc_i_apply_coefs(PL_Lpc* l, double* aOut)
{
    int k;

    aOut[0] = 1.0;
    for (k = 1; k <= l->order; ++k)
        aOut[k] = (l->coefIdx >= 0 && l->aHist != NULL)
            ? l->aHist[l->coefIdx][k] : l->aCur[k];
    l->bweGain = 1.0;
}

/* ---- Zeitbezug gegen den GEMEINSAMEN Verlauf (WP-72b) ------------------ */
/* Wie lpc_sync_coefs, aber der Ring gehoert der gemeinsamen Analyse. Der
 * Zeitstempel wird gegen die gemeinsame Uhr (shared->tAbs) geprueft; die
 * Verzoegerung dieser Stimme ist l->delay (durch attach_shared an die
 * gemeinsame gekoppelt). */

void pl_lpc_analyze(PL_Lpc* l, const float* const* in, float* const* residual,
                    int nChannels, int nSamples)
{
    int i, ch, k;

    if (l == NULL || !l->prepared || residual == NULL || nSamples <= 0)
        return;
    if (nSamples > l->maxBlock)
        nSamples = l->maxBlock;
    if (nChannels > l->nChannels)
        nChannels = l->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    /* Die Bandwidth Expansion und die Praegestaerke werden nachgefuehrt,
     * damit ein Parameterwechsel die Pole nicht sprunghaft verschiebt.
     * WP-99e: Die Daempfung greift ASYMMETRISCH - nach UNTEN (mehr Daempfung,
     * z. B. Note-On, Pitch-Sprung) mit 3 ms, damit die Nadelpole waehrend der
     * ersten Attack-Millisekunden gar nicht erst aufschwingen; nach OBEN
     * (weniger Daempfung) weiterhin weich mit 20 ms. */
    {
        const double gTau = (l->gamma < l->gammaCur) ? 0.003 : 0.020;
        const double gCoef = 1.0 - exp(-(double)nSamples
                                       / (gTau * l->sampleRate));
        const double mixCoef = 1.0 - exp(-(double)nSamples
                                         / (0.020 * l->sampleRate));
        l->gammaCur += (l->gamma - l->gammaCur) * gCoef;
        if (fabs(l->gammaCur - l->gamma) < 1.0e-6)
            l->gammaCur = l->gamma;
        /* WP-75: keine faktorabhaengige Absenkung mehr (siehe oben). Der
         * Wert kommt starr von aussen; geglaettet wird nur der Sprung beim
         * Parameterwechsel. */
        {
            const double mixTarget = l->formantMix;
            l->mixCur += (mixTarget - l->mixCur) * mixCoef;
            if (fabs(l->mixCur - mixTarget) < 1.0e-6)
                l->mixCur = mixTarget;
        }
    }

    if (l->shared != NULL) {
        /* Gemeinsame Analyse: Whitening IMMER mit der QUELL-Huellkurve A_src(z)
         * (ungedaempfter Satz aus shared->aCur, mit stimmenspezifischer BWE/Mix).
         * Die NN-Verschiebung 1/A_nn(z) wird erst bei pl_lpc_synthesize() auf
         * dem zeitrichtigen Satz angewendet! */
        const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
        const double* aBase = l->shared->aCur;
        l->aCur[0] = 1.0;
        pl_lpc_i_damp_coefs(aBase, l->aCur, l->order, gkBase);
        l->lastActive = l->shared->lastActive;
    } else {
        /* Ungeteilter Modus: Eingangs-RMS VOR dem Ablegen im Verlauf nachfuehren
         * (gleiche 20-ms-Zeitkonstante wie rmsOut). */
        {
            double blockRms = 0.0;
            const double cIn = 1.0 - exp(-(double)nSamples / (0.020 * l->sampleRate));
            /* WP-104: 15-ms-Peak-Hold (siehe pl_lpc_shared_process). */
            const double cPk = 1.0 - exp(-(double)nSamples / (0.015 * l->sampleRate));
            if (in != NULL && in[0] != NULL) {
                double acc = 0.0;
                if (l->nChannels >= 2 && nChannels >= 2 && in[1] != NULL) {
                    for (k = 0; k < nSamples; ++k) {
                        const double raw0 = (double)in[0][k];
                        const double raw1 = (double)in[1][k];
                        const double v0 = isfinite(raw0) ? raw0 : 0.0;
                        const double v1 = isfinite(raw1) ? raw1 : 0.0;
                        const double v = 0.5 * (v0 + v1);
                        acc += v * v;
                    }
                } else {
                    for (k = 0; k < nSamples; ++k) {
                        const double raw = (double)in[0][k];
                        const double v = isfinite(raw) ? raw : 0.0;
                        acc += v * v;
                    }
                }
                blockRms = sqrt(acc / (double)nSamples);
                if (blockRms > 1.0e-5 && !(l->rmsIn > 1.0e-5))
                    l->rmsIn = blockRms;
                else
                    l->rmsIn += (blockRms - l->rmsIn) * cIn;
            } else {
                l->rmsIn += (0.0 - l->rmsIn) * cIn;
            }
            if (blockRms > l->rmsInBurst)
                l->rmsInBurst = blockRms;
            else
                l->rmsInBurst += (blockRms - l->rmsInBurst) * cPk;
            if (blockRms > l->rmsInPeak)
                l->rmsInPeak = blockRms;
            l->blockRmsCur = blockRms;
            pl_lpc_i_onset_track_block(blockRms, l->rmsIn, nSamples, l->sampleRate,
                                  l->winLen, l->updSamples,
                                  &l->kOnsetBoostLeft, &l->rmsPrevBlock,
                                  &l->wasQuiet, &l->wasDeepSilence,
                                  &l->snapNextEst, &l->onsetAge);
        }

        if (l->updLeft <= 0) {
            int active = 0;
            const int paused = pl_lpc_i_is_paused(l->blockRmsCur, l->rmsIn,
                                             l->rmsInPeak, l->kValid);
            if (!paused) {
                /* C4: genau eine Schaetzung je Update (Mono-Summe bei Stereo). */
                if (lpc_autocorrelation(l, 0)) {
                    double aNew[PL_LPC_ORDER + 1];
                    double kNew[PL_LPC_ORDER + 1];
                    if (pl_lpc_i_levinson(l->acf, aNew, l->order, kNew)) {
                        double aSm[PL_LPC_ORDER + 1];
                        memset(aSm, 0, sizeof(aSm));

                        if (l->cepstrumEnabled && l->ceps != NULL) {
                            pl_lpc_i_smooth_reflection_ceps(
                                l->kCur, &l->kValid, kNew, l->order,
                                l->updSamples, l->sampleRate, l->ceps,
                                l->lookaheadEnabled);
                        } else {
                            pl_lpc_i_smooth_reflection(
                                l->kCur, &l->kValid, kNew,
                                l->order, l->updSamples, l->sampleRate,
                                &l->kOnsetBoostLeft,
                                &l->snapNextEst, l->onsetAge);
                        }
                        /* Whitening stets aus den geglaetteten QUELL-Koeffizienten
                         * (A_src); NN-Ziel 1/A_nn wird erst in pl_lpc_synthesize()
                         * erzeugt, damit sich A_nn im ungeteilten Pfad nicht selbst
                         * aufhebt. */
                        pl_lpc_i_from_reflection(l->kCur, aSm, l->order);

                        {
                            const double gkBase = l->gammaCur
                                * pl_lpc_mix_curve(l->mixCur);
                            pl_lpc_i_damp_coefs(aSm, aSm, l->order, gkBase);
                        }

                        memcpy(l->aCur, aSm,
                               sizeof(double) * (PL_LPC_ORDER + 1));
                        active = 1;
                    }
                }
            } else {
                /* Pausen-Freeze: Koeffizienten unveraendert, Zeitstempel laeuft. */
                active = l->lastActive;
            }
            if (l->kOnsetBoostLeft > 0) {
                l->kOnsetBoostLeft = (l->kOnsetBoostLeft > l->updSamples)
                    ? (l->kOnsetBoostLeft - l->updSamples) : 0;
            }
            l->lastActive = active;
            l->updLeft = l->updSamples;
            lpc_store_coefs(l, l->aCur, l->kCur, l->kValid, l->rmsIn);
        }
    }

    /* Inverse Filterung mit dem Satz, der fuer diesen Block gilt.
     * WP-88c: ein gespiegeltes Koeffizienten-Array und ein zusammenhaengendes
     * SIMD-Dot ersetzen die maskierte Einzelabfrage pro Tap. */
    {
        const int ord = l->order;
        double aRev[PL_LPC_ORDER];
        int kk;
        /* WP-104: Solange noch kein gueltiger Satz existiert (Kaltstart nach
         * Reset, aCur = [1, 0, ...]), darf der Residual NICHT das rohe Signal
         * sein. PSYNCs 40-ms-OLA-Fenster kreuzt sonst Sample 2048 und schiebt
         * un-gewhitete Rohdaten in den frisch scharfen 1/A(z)-Filter
         * (gemessen: +35..+46 dB Ausreisser, ~0,8 s Nachklingen). */
        const int haveEstimate = (l->shared != NULL) ? l->shared->kValid
                                                     : l->kValid;

        for (kk = 0; kk < ord; ++kk)
            aRev[kk] = l->aCur[ord - kk];

        for (i = 0; i < nSamples; ++i) {
            for (ch = 0; ch < l->nChannels; ++ch) {
                const float* src = (in != NULL)
                    ? ((ch < nChannels && in[ch] != NULL) ? in[ch] : in[0])
                    : NULL;
                double raw = (src != NULL) ? (double)src[i] : 0.0;
                if (!isfinite(raw))
                    raw = 0.0;
                const double x = raw - l->preAlpha * l->preState[ch];
                double e = x;
                int pos = l->invPos[ch];
                const int base = pos + (PL_LPC_STATE_RING - (ord - 1));

                l->preState[ch] = raw;

                e -= pl_simd_dot_f64(aRev, &l->invState[ch][base], ord);
                pos = (pos + 1) & PL_LPC_STATE_MASK;
                l->invState[ch][pos] = x;
                l->invState[ch][pos + PL_LPC_STATE_RING] = x;
                l->invPos[ch] = pos;

                /* Im gemeinsamen Modus fuehrt die shared-Instanz den Ring. */
                if (l->shared == NULL)
                    l->win[ch][l->winPos] = (float)x;

                if (!isfinite(e))
                    e = 0.0;
                if (residual[ch] != NULL)
                    residual[ch][i] = haveEstimate ? (float)e : 0.0f;
            }
            if (l->shared == NULL) {
                l->winPos = (l->winPos + 1) % l->winLen;
                /* Fix (WP-48): Fuellstand des Analysefensters mitzaehlen. */
                if (l->winFill < l->winLen)
                    l->winFill++;
            }
        }
    }

    if (l->shared == NULL) {
        l->tAbs   += nSamples;
        l->updLeft -= nSamples;
        if (l->updLeft < 0)
            l->updLeft = 0;
    }
}

/* ---- 2b. Impulsantwort fuer den Formant-Shift-Pfad (WP-62) -------------- */
static void lpc_build_ir(PL_Lpc* l, const double* aIn, double alpha)
{
    double fwdState[PL_LPC_ORDER];
    double* h = l->irScratch;
    double de = 0.0;
    int need, n, k;

    if (!isfinite(alpha) || alpha < 0.25)
        alpha = 0.25;
    if (alpha > 4.0)
        alpha = 4.0;

    need = (int)ceil(alpha * (double)(l->irTaps - 1)) + 2;
    if (need < 2)
        need = 2;
    if (need > l->irScratchLen)
        need = l->irScratchLen;

    memset(fwdState, 0, sizeof(fwdState));

    /* Ungestauchte Antwort auf einen Einheitsimpuls. */
    for (n = 0; n < need; ++n) {
        const double e = (n == 0) ? 1.0 : 0.0;
        double y = e;
        double yo;

        for (k = 1; k <= l->order; ++k)
            y += aIn[k] * fwdState[k - 1];
        if (!isfinite(y) || fabs(y) > 1.0e6)
            y = 0.0;

        for (k = l->order; k > 1; --k)
            fwdState[k - 1] = fwdState[k - 2];
        fwdState[0] = y;

        yo = y + l->preAlpha * de;
        de = isfinite(yo) ? yo : 0.0;

        h[n] = de;
    }

    /* Zeitskalierung h'(n) = alpha * h(alpha*n), linear interpoliert. */
    for (n = 0; n < l->irTaps; ++n) {
        const double pos = alpha * (double)n;
        if (pos >= (double)(need - 1)) {
            l->ir[n] = 0.0;
        } else {
            const int i0 = (int)floor(pos);
            const double fr = pos - (double)i0;
            l->ir[n] = alpha * (h[i0] + (h[i0 + 1] - h[i0]) * fr);
        }
    }
    /* Sanftes Hann-Ausklingen auf den letzten (32 * srScale) Taps. */
    {
        const int fade = (l->irTaps / 16 > 0) ? (l->irTaps / 16) : 1;
        for (n = l->irTaps - fade; n < l->irTaps; ++n) {
            const double t = (double)(n - (l->irTaps - fade))
                           / (double)(fade - 1 > 0 ? fade - 1 : 1);
            const double w = 0.5 * (1.0 + cos(PL_LPC_PI * t));
            l->ir[n] *= w;
        }
    }
    l->ir[l->irTaps - 1] = 0.0;
}

/* ---- 2c. Spektral-Warp fuer WP-98 (SpecWarp512 -> Standard-IIR) --------- */
/* Verschiebt die Huelle |1/A(e^jw)| um den Faktor beta: der Betrag wird an
 * der Stelle k/beta gelesen, per Levinson-Durbin wieder zu einem stabilen
 * Praediktor gemacht und der Anregungsgewinn energieangepasst. */
static int lpc_spec_warp(PL_Lpc* l, const double* aIn, int order,
                         double beta, int nSamples,
                         double* aOut, double* outGain)
{
    double r[PL_LPC_ORDER + 1];
    double tmp[PL_LPC_ORDER + 1];
    double kNew[PL_LPC_ORDER + 1];
    double origSum = 0.0, warpSum = 0.0;
    double err;
    int k, i, j;

    if (l == NULL || aIn == NULL || aOut == NULL || outGain == NULL
        || l->warpRfft == NULL || !isfinite(beta) || !(beta > 0.0))
        return 0;

    memset(l->warpTd, 0, (size_t)l->warpFftN * sizeof(float));
    l->warpTd[0] = 1.0f;
    for (k = 1; k <= order && k < l->warpFftN; ++k)
        l->warpTd[k] = (float)(-aIn[k]);

    pl_rfft_forward(l->warpRfft, l->warpTd, l->warpFd);

    /* WP-99e: Boden 1e-6 statt 1e-8. Auf Nadelpolen (+60 dB) rutschte die
     * Inversion sonst in eine praktisch singulaere Toeplitz-Matrix und der
     * Levinson-Schritt lieferte Ausreisser-Reflexionen. 1e-6 laesst weiterhin
     * 60 dB Dynamik zu. */
    for (k = 0; k <= l->warpFftN2; ++k) {
        const float re = crealf(l->warpFd[k]);
        const float im = cimagf(l->warpFd[k]);
        float s = 1.0f / (re * re + im * im + 1.0e-6f);
        if (!isfinite(s) || s < 0.0f)
            s = 0.0f;
        l->warpSpec[k] = s;
    }
    origSum = 0.5 * ((double)l->warpSpec[0]
                     + (double)l->warpSpec[l->warpFftN2]);
    for (k = 1; k < l->warpFftN2; ++k)
        origSum += (double)l->warpSpec[k];

    {
        const float invBeta = (float)(1.0 / beta);
        for (k = 0; k <= l->warpFftN2; ++k) {
            const float pos = (float)k * invBeta;
            float val;
            if (pos <= 0.0f) {
                val = l->warpSpec[0];
            } else if (pos >= (float)l->warpFftN2) {
                val = l->warpSpec[l->warpFftN2];
            } else {
                const int b0 = (int)pos;
                const float fr = pos - (float)b0;
                val = l->warpSpec[b0]
                    + (l->warpSpec[b0 + 1] - l->warpSpec[b0]) * fr;
            }
            l->warpFd[k] = cmplxf(val, 0.0f);
        }
    }
    warpSum = 0.5 * ((double)crealf(l->warpFd[0])
                     + (double)crealf(l->warpFd[l->warpFftN2]));
    for (k = 1; k < l->warpFftN2; ++k)
        warpSum += (double)crealf(l->warpFd[k]);

    pl_rfft_backward(l->warpRfft, l->warpFd, l->warpTd);

    for (k = 0; k <= order && k < l->warpFftN; ++k)
        r[k] = (double)l->warpTd[k];
    if (!isfinite(r[0]) || !(r[0] > 1.0e-12))
        return 0;
    r[0] *= (1.0 + 1.0e-6);

    /* Levinson-Durbin mit harter Reflexionsklemmung -> garantiert stabil.
     * WP-99e: Klemmung jetzt bei +-0.992 (vorher 0.995) und die Koeffizienten
     * werden als Reflexionen in kNew gesammelt, weil der Satz anschliessend
     * geglaettet und aus den Reflexionen neu aufgebaut wird. */
    memset(aOut, 0, sizeof(double) * (size_t)(order + 1));
    aOut[0] = 1.0;
    for (i = 0; i <= order; ++i)
        kNew[i] = 0.0;
    err = r[0];
    for (i = 1; i <= order; ++i) {
        double acc = r[i];
        double rc;
        for (j = 1; j < i; ++j)
            acc -= aOut[j] * r[i - j];
        rc = acc / err;
        if (!isfinite(rc)) {
            aOut[0] = 1.0;
            for (j = 1; j <= order; ++j)
                aOut[j] = 0.0;
            return 0;
        }
        if (rc > 0.992)  rc = 0.992;
        if (rc < -0.992) rc = -0.992;
        kNew[i] = rc;
        memcpy(tmp, aOut, sizeof(double) * (size_t)i);
        aOut[i] = rc;
        for (j = 1; j < i; ++j)
            aOut[j] = tmp[j] - rc * tmp[i - j];
        err *= (1.0 - rc * rc);
        if (!(err > 1.0e-12)) {
            for (j = i + 1; j <= order; ++j)
                kNew[j] = 0.0;
            break;
        }
    }

    {
        const double ratio = (warpSum > 1.0e-12 && origSum > 1.0e-12)
                                ? (origSum / warpSum) : 1.0;
        double g = sqrt((err > 1.0e-12 ? err : 1.0) * ratio);
        double alpha;

        if (!isfinite(g))
            g = 1.0;
        /* WP-99e: Gewinnfenster [0.35, 2.5] statt [0.25, 4.0]. */
        if (g < 0.35) g = 0.35;
        if (g > 2.5)  g = 2.5;

        /* WP-99e + WP-115: Keep 25 ms EMA on steady vowels and smooth glides
         * (preserving WP-99e zero-spike stability on Nicolas Vocal Glide up.wav),
         * while accelerating smoothly down to 3 ms on large spectral jumps
         * (e.g. sibilant -> vowel) in Cepstrum LPC so a sibilant high-pass filter
         * cannot linger 50 ms into the next vowel. Classic LPC stays bit-identical. */
        {
            double tau = 0.025;
            if (l->cepstrumEnabled && l->kWarpValid) {
                const int mN = (order < 16) ? order : 16;
                double sumDiff = 0.0;
                for (i = 1; i <= mN; ++i)
                    sumDiff += fabs(kNew[i] - l->kWarpCur[i]);
                {
                    const double meanDiff = (mN > 0) ? (sumDiff / (double)mN) : 0.0;
                    if (meanDiff > 0.04) {
                        double frac = (meanDiff - 0.04) / 0.12;
                        if (frac > 1.0) frac = 1.0;
                        tau = 0.025 + (0.003 - 0.025) * frac;
                    }
                }
            }
            alpha = (l->sampleRate > 0.0 && nSamples > 0)
                        ? 1.0 - exp(-(double)nSamples / (tau * l->sampleRate))
                        : 1.0;
        }
        if (alpha < 0.0) alpha = 0.0;
        if (alpha > 1.0) alpha = 1.0;
        if (!l->kWarpValid) {
            l->kWarpCur[0] = 1.0;
            for (i = 1; i <= order; ++i)
                l->kWarpCur[i] = kNew[i];
            l->warpGainCur = g;
            l->kWarpValid = 1;
        } else {
            for (i = 1; i <= order; ++i)
                l->kWarpCur[i] += (kNew[i] - l->kWarpCur[i]) * alpha;
            l->warpGainCur += (g - l->warpGainCur) * alpha;
        }
        pl_lpc_i_from_reflection(l->kWarpCur, aOut, order);
        *outGain = l->warpGainCur;
    }
    return 1;
}

/* ---- 3. Forward-Filterung ---------------------------------------------- */
void pl_lpc_synthesize(PL_Lpc* l, const float* const* residual,
                       float* const* out, int nChannels, int nSamples)
{
    double a[PL_LPC_ORDER + 1];
    double aRev[PL_LPC_ORDER];
    double irRev[PL_LPC_IR_MAX_TAPS];
    long long tAna;
    double rmsInRef = 0.0;
    /* WP-104: zeitgleiche 15-ms-Peak-Hold-Referenz fuer die Burst-Sperre. */
    double rmsInBurstRef = 0.0;
    double gStart, gEnd;
    /* WP-99e: burstGain-Rampe getrennt von der gainCur-Rampe fuehren. */
    double bStartVal = 1.0, bEndVal = 1.0;
    int i, ch, k, useIr = 0, useWarp = 0;
    int edgeSteep = 0;
    long long blkShift = 0LL;

    if (l == NULL || !l->prepared || out == NULL || nSamples <= 0)
        return;
    if (nSamples > l->maxBlock)
        nSamples = l->maxBlock;
    if (nChannels > l->nChannels)
        nChannels = l->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    pl_lpc_i_update_tracking(l);

    /* Task 4: Cepstrum LPC analysiert Block t0 und stellt tAbs danach auf
     * t0 + nSamples. Die Synthese muss deshalb um genau einen Block
     * zurueckgreifen, damit 1/A(z) auf demselben Block liegt wie das
     * Whitening. Classic LPC bleibt bei 0 (bit-identisch). */
    {
        const int cepsActive = (l->shared != NULL)
            ? (l->shared->cepstrumEnabled != 0)
            : (l->cepstrumEnabled != 0);
        blkShift = cepsActive ? (long long)nSamples : 0LL;
    }

    /* Erster Satz des Blocks; Zeitbezug = exakt um l->delay zurueck, damit
     * Whitening A_src(t) und Synthese 1/A(t) stets paarig zum selben
     * Analysezeitpunkt passen (kein Resonanz-Ueberschwinger bei Vokal-/
     * Sibilant-Wechseln). */
    {
        if (l->shared != NULL) {
            tAna = pl_lpc_shared_time(l->shared) - blkShift
                 - (long long)l->delay;
            (void)pl_lpc_i_sync_coefs_shared(l, tAna);
            if (l->sharedCoefIdx >= 0) {
                rmsInRef = l->shared->rmsHist[l->sharedCoefIdx];
                rmsInBurstRef =
                    l->shared->rmsBurstHist[l->sharedCoefIdx];
            }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
            if (l->nnEnabled && l->sharedCoefIdx >= 0
                && l->shared->kValidHist[l->sharedCoefIdx]) {
                double kTgt[PL_LPC_ORDER + 1];
                double aNn[PL_LPC_ORDER + 1];
                const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
                double eSrc, eTgt, gRatio;
                lpc_formant_nn_k(l, l->shared->kHist[l->sharedCoefIdx],
                                 kTgt, nSamples);
                pl_lpc_i_from_reflection(kTgt, aNn, l->order);
                a[0] = 1.0;
                pl_lpc_i_damp_coefs(aNn, a, l->order, gkBase);
                /* Fix 1: analytischer Gewinnabgleich G_src/G_tgt, damit der
                 * NN-Ziel-Satz (z. B. bei Down-Pitch C2) nicht 3..5x heisser
                 * ist als die Quell-Huellkurve. */
                eSrc = pl_lpc_i_pred_err_prod(l->shared->kHist[l->sharedCoefIdx],
                                         l->order, gkBase);
                eTgt = pl_lpc_i_pred_err_prod(kTgt, l->order, gkBase);
                gRatio = sqrt(eTgt / eSrc);
                if (!isfinite(gRatio)) gRatio = 1.0;
                if (gRatio < 0.15) gRatio = 0.15;
                if (gRatio > 3.0)  gRatio = 3.0;
                l->bweGain = gRatio;
            } else {
                pl_lpc_i_apply_coefs_shared(l, a);
            }
#else
            pl_lpc_i_apply_coefs_shared(l, a);
#endif
        } else {
            tAna = l->tAbs - blkShift - (long long)l->delay;
            (void)lpc_sync_coefs(l, tAna);
            if (l->coefIdx >= 0 && l->rmsHist != NULL) {
                rmsInRef = l->rmsHist[l->coefIdx];
                if (l->rmsBurstHist != NULL)
                    rmsInBurstRef = l->rmsBurstHist[l->coefIdx];
            }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
            if (l->nnEnabled && l->coefIdx >= 0 && l->kHist != NULL
                && l->kValidHist != NULL && l->kValidHist[l->coefIdx]) {
                double kTgt[PL_LPC_ORDER + 1];
                double aNn[PL_LPC_ORDER + 1];
                const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
                double eSrc, eTgt, gRatio;
                lpc_formant_nn_k(l, l->kHist[l->coefIdx], kTgt, nSamples);
                pl_lpc_i_from_reflection(kTgt, aNn, l->order);
                a[0] = 1.0;
                pl_lpc_i_damp_coefs(aNn, a, l->order, gkBase);
                /* Fix 1: analytischer Gewinnabgleich G_src/G_tgt (siehe oben). */
                eSrc = pl_lpc_i_pred_err_prod(l->kHist[l->coefIdx], l->order, gkBase);
                eTgt = pl_lpc_i_pred_err_prod(kTgt, l->order, gkBase);
                gRatio = sqrt(eTgt / eSrc);
                if (!isfinite(gRatio)) gRatio = 1.0;
                if (gRatio < 0.15) gRatio = 0.15;
                if (gRatio > 3.0)  gRatio = 3.0;
                l->bweGain = gRatio;
            } else {
                pl_lpc_i_apply_coefs(l, a);
            }
#else
            pl_lpc_i_apply_coefs(l, a);
#endif
        }
    }

    /* WP-62: Bei formantShift < 1 wandert die Spektralhuelle mit der Tonhoehe.
     * Paket D.2: Solange formantShift < 0.999 gesetzt ist, bleibt der FIR-Zweig
     * auch beim Durchgang durch alpha == 1.0 durchgehend aktiv (kein harter
     * Sprung zwischen FIR-Historie und eingefrorenem IIR-Zustand bei Vibrato).
     * Bei Default formantShift == 1.0 (>= 0.999) laeuft weiterhin der schnelle IIR. */
    if (l->formantShift < 0.999) {
        const double fr = (isfinite(l->factor) && l->factor > 0.0)
                              ? l->factor : 1.0;
        /* WP-98: direkte Formant-Skalierung komponiert mit der Stauchung. */
        double alpha = pow(fr, 1.0 - l->formantShift) * l->formantScale;
        if (!isfinite(alpha) || alpha < 0.25)
            alpha = 0.25;
        if (alpha > 4.0)
            alpha = 4.0;
        lpc_build_ir(l, a, alpha);
        useIr = 1;
    } else if (fabs(l->formantScale - 1.0) > 1.0e-4
               && l->warpRfft != NULL) {
        /* WP-98: SpecWarp512 im Standard-IIR-Pfad (kein FIR, kein Wechsel der
         * Filtertopologie -> klickfrei beim Hochdrehen von 0 %). */
        double aWarp[PL_LPC_ORDER + 1];
        double wGain = 1.0;
        if (lpc_spec_warp(l, a, l->order, l->formantScale, nSamples,
                          aWarp, &wGain)) {
            for (k = 1; k <= l->order; ++k)
                a[k] = aWarp[k];
            l->bweGain *= wGain;
            if (!isfinite(l->bweGain) || l->bweGain < 0.15)
                l->bweGain = 0.15;
            if (l->bweGain > 4.0)
                l->bweGain = 4.0;
            useWarp = 1;
        }
    } else {
        /* WP-99e: Warp inaktiv -> beim Wiedereinschalten wieder vom aktuellen
         * Huellkurven-Satz starten (sonst springt die Glaettung aus einem
         * veralteten Polsatz). */
        l->kWarpValid  = 0;
        l->warpGainCur = 1.0;
    }

    /* WP-88c: gespiegelte Koeffizienten fuer das SIMD-Dot. */
    if (useIr) {
        for (k = 0; k < l->irTaps; ++k)
            irRev[k] = l->ir[l->irTaps - 1 - k];
    } else {
        for (k = 0; k < l->order; ++k)
            aRev[k] = a[l->order - k];
    }

    /* Paket S.2: Voraussetzungen fuer den Pegelregler, der JETZT erst nach dem
     * unskalierten Filterdurchlauf folgt (Hysterese fuer den -50-dBFS-Pausen-
     * Freeze und der Flankenschutz). */
    {
        if (rmsInRef > l->rmsInPeak)
            l->rmsInPeak = rmsInRef;
        if (l->rmsInPeak < 0.006) {
            /* Leises synthetisches Testsignal (z. B. psola_formant bei -53 dBFS). */
            l->gainActive = (rmsInRef >= 0.0005 && l->rmsOut >= 0.0005) ? 1 : 0;
        } else if (!l->gainActive) {
            if (rmsInRef >= 0.006 && l->rmsOut >= PL_LPC_GAIN_ACTIVE_RMS)
                l->gainActive = 1;
        } else {
            if (rmsInRef < PL_LPC_GAIN_ACTIVE_RMS || l->rmsOut < PL_LPC_GAIN_ACTIVE_RMS)
                l->gainActive = 0;
        }

        if (l->rmsInPrev > 0.0) {
            if (rmsInRef > 2.2 * l->rmsInPrev || rmsInRef < 0.45 * l->rmsInPrev) {
                const int edgeHold = (int)(0.030 * l->sampleRate);
                if (l->onsetHoldLeft < edgeHold)
                    l->onsetHoldLeft = edgeHold;
                edgeSteep = 1;
            }
        }

        gStart = l->gainCur;
        gEnd = gStart;
    }

    /* ---- Pass 1: unskaliert in synBuf filtern, exakten Block-RMS messen ---- */
    {
        const double trackCoef = 1.0 - exp(-1.0 / (0.020 * l->sampleRate));
        l->accOut = 0.0;
        for (i = 0; i < nSamples; ++i) {
        l->trackMix += (l->trackMixTarget - l->trackMix) * trackCoef;
        if (l->trackMixTarget == 0.0 && l->trackMix < 1.0e-6)
            l->trackMix = 0.0;
        else if (l->trackMixTarget == 1.0 && l->trackMix > 1.0 - 1.0e-6)
            l->trackMix = 1.0;

        /* IIR-Zweig: Satzwechsel sample-genau nachziehen. Im NN-Pfad bleibt der
         * pro Block berechnete Ziel-Satz konstant, der Cursor rueckt mit. */
        if (!useIr && i > 0) {
            const int changed = (l->shared != NULL)
                ? pl_lpc_i_sync_coefs_shared(l, tAna + i)
                : lpc_sync_coefs(l, tAna + i);
            /* WP-98: im Warp-Pfad aRev NICHT mit ungewarpter Koeffizienten
             * ueberschreiben, wenn delay % 128 != 0 mitten im Frame. */
            if (changed && !l->nnEnabled && !useWarp) {
                if (l->shared != NULL)
                    pl_lpc_i_apply_coefs_shared(l, a);
                else
                    pl_lpc_i_apply_coefs(l, a);
                for (k = 0; k < l->order; ++k)
                    aRev[k] = a[l->order - k];
            }
        }

        for (ch = 0; ch < l->nChannels; ++ch) {
            const float* src = (residual != NULL)
                ? ((ch < nChannels && residual[ch] != NULL)
                       ? residual[ch] : residual[0])
                : NULL;
            double e = (src != NULL) ? (double)src[i] : 0.0;
            double yout = 0.0;
            if (!isfinite(e))
                e = 0.0;

            if (l->trackCur > 0.0) {
                const double hp = l->tb0 * e + l->tb1 * l->trX1[ch]
                                + l->tb2 * l->trX2[ch]
                                - l->ta1 * l->trY1[ch] - l->ta2 * l->trY2[ch];
                const double hpSafe = isfinite(hp) ? hp : 0.0;
                l->trX2[ch] = l->trX1[ch];
                l->trX1[ch] = e;
                l->trY2[ch] = l->trY1[ch];
                l->trY1[ch] = hpSafe;
                if (l->trackMix > 0.0)
                    e = (1.0 - l->trackMix) * e + l->trackMix * hpSafe;
            }

            if (useIr) {
                double acc;
                const int idx = l->irPos;
                l->irHist[ch][idx] = e;
                l->irHist[ch][idx + l->irTaps] = e;
                acc = pl_simd_dot_f64(irRev, &l->irHist[ch][idx + 1],
                                      l->irTaps);
                if (!isfinite(acc))
                    acc = 0.0;
                yout = acc * l->bweGain;
            } else {
                double y = e;
                double yo;
                int pos = l->fwdPos[ch];
                const int base = pos + (PL_LPC_STATE_RING - (l->order - 1));

                y += pl_simd_dot_f64(aRev, &l->fwdState[ch][base], l->order);

                if (!isfinite(y) || fabs(y) > 1.0e6) {
                    y = 0.0;
                    memset(l->fwdState[ch], 0, sizeof(l->fwdState[ch]));
                    l->deState[ch] = 0.0;
                }

                pos = (pos + 1) & PL_LPC_STATE_MASK;
                l->fwdState[ch][pos] = y;
                l->fwdState[ch][pos + PL_LPC_STATE_RING] = y;
                l->fwdPos[ch] = pos;

                yo = y * l->bweGain + l->preAlpha * l->deState[ch];
                l->deState[ch] = isfinite(yo) ? yo : 0.0;
                yout = l->deState[ch];
            }

            /* Unskaliert ablegen; Pegel UNGESKALIERT auf Kanal 0 messen. */
            l->synBuf[ch][i] = isfinite(yout) ? yout : 0.0;
            if (ch == 0 && isfinite(yout))
                l->accOut += yout * yout;
        }
        if (useIr)
            l->irPos = (l->irPos + 1) % l->irTaps;
        }
    }

    /* ---- Regler im SELBEN Block (Fix 2): blockOutRms -> rmsOut -> gainCur ---
     * Ein +13-dB-Burst wird damit noch im 2,67-ms-Block erkannt und gedeckelt,
     * statt erst im naechsten Block (das war die Ursache des Ueberschwingers). */
    {
        const double blockOutRms = sqrt(l->accOut / (double)nSamples);
        const double rmsInEff = (rmsInRef > 1.0e-6) ? rmsInRef : 1.0e-6;
        const double gTau = (l->coldLeft > 0) ? 0.040 : 0.100;
        const double gBlock = 1.0 - exp(-(double)nSamples / (gTau * l->sampleRate));

        /* Ausgangshuelle wie bisher (20 ms) fuer den Regler. Der INSTANTANE
         * blockOutRms wird NUR fuer den harten Burst-Deckel benutzt - so bleibt
         * das Regelverhalten der bestehenden Pegel-Tests (S1/S2b/S3a) erhalten,
         * waehrend Attack-Bursts trotzdem im selben Block gedeckelt werden. */
        gEnd = gStart;
        {
            const double rmsOutEff = (l->rmsOut > 1.0e-6) ? l->rmsOut : 1.0e-6;
            /* Reglerziel aus der VERZOEGERTEN Ausgangshuelle - exakt wie bisher,
             * damit S1/S2b/S3a unveraendert bleiben. Der Attack-Burst wird von
             * der separaten Ausgangssperre unten abgefangen. */
            double target = rmsInEff / rmsOutEff;

            if (target < 0.25) target = 0.25;
            if (target > 3.0)  target = 3.0;

            /* Regler wie bisher (Package S/F.1b): im Onset-/Flankenschutz nur
             * Erholung unter 1.0, im eingeschwungenen Zustand beide Richtungen,
             * in der Pause einfrieren. Der Schutz gegen Attack-Ausbrueche kommt
             * aus dem harten Block-Deckel weiter unten, der UNABHAENGIG vom
             * Regelzweig greift (auch bei gainCur am Boden / onsetHold). Damit
             * bleiben die bestehenden Pegel-Tests S1/S2b/S3a unberuehrt. */
            if (l->gainActive) {
                if (l->onsetHoldLeft > 0 || edgeSteep) {
                    /* F.1b: keinen Aufwaerts-Boost > 1.0; Erholung < 1.0 -> 1.0
                     * nur, wenn der Ausgang tatsaechlich LEISER als der Eingang. */
                    if (gStart < 1.0 && target > gStart
                        && blockOutRms <= rmsInRef) {
                        const double holdTarget = (target < 1.0) ? target : 1.0;
                        const double recBlock = 1.0 - exp(-(double)nSamples
                                                          / (0.030 * l->sampleRate));
                        gEnd = gStart + (holdTarget - gStart) * recBlock;
                        if (gEnd < 0.10) gEnd = 0.10;
                        if (gEnd > 1.0)  gEnd = 1.0;
                    }
                } else {
                    gEnd = gStart + (target - gStart) * gBlock;
                    if (gEnd < 0.10) gEnd = 0.10;
                    if (gEnd > 3.0)  gEnd = 3.0;
                    if (l->coldLeft > 0)
                        l->coldLeft = (l->coldLeft > nSamples)
                            ? (l->coldLeft - nSamples) : 0;
                }
            } else {
                l->coldLeft = (int)(0.250 * l->sampleRate);
                l->onsetHoldLeft = (int)(0.030 * l->sampleRate);
                gEnd = gStart;
            }
            /* Attack-Sperre UNABHAENGIG vom Regelzweig: stetige Kennlinie ab
             * 2.0x Eingangs-RMS (keine harte 2.5->1.5-Abrisskante), sanft ueber
             * die 128 Samples des Blocks heruntergerampt (klickfrei!) und
             * weich (12 ms) wieder erholt. */
            {
                const double bgStart = l->burstGain;
                /* WP-104: Referenz ist die lautere der beiden Hüllen. Die
                 * 20-ms-Mittelung (rmsInRef) bleibt fuer gainCur/Level-Regel
                 * unveraendert; nur die Burst-Sperre prueft gegen die
                 * 15-ms-Spitze, damit ein einzelner Glottis-Puls keinen
                 * Limiter-Duck (f0/2-Subharmonik) ausloest. */
                const double burstRef = (rmsInBurstRef > rmsInRef)
                    ? rmsInBurstRef : rmsInRef;
                double need = 1.0;
                if (burstRef > 1.0e-5 && blockOutRms * gStart > 2.0 * burstRef
                    && gStart > 1.0e-9) {
                    need = (2.0 * burstRef) / (blockOutRms * gStart);
                    if (need < 0.02) need = 0.02;
                    if (need > 1.0)  need = 1.0;
                }
                if (need < bgStart) {
                    l->burstGain = need;
                } else {
                    const double cUp = 1.0 - exp(-(double)nSamples
                                                 / (0.012 * l->sampleRate));
                    l->burstGain = bgStart + (need - bgStart) * cUp;
                    if (l->burstGain > 1.0) l->burstGain = 1.0;
                }
                /* Ausgangshuelle fuer den NAECHSTEN Block (20 ms, wie bisher). */
                if (isfinite(blockOutRms)) {
                    const double cOut = 1.0 - exp(-(double)nSamples / (0.020 * l->sampleRate));
                    l->rmsOut += (blockOutRms - l->rmsOut) * cOut;
                }
                if (l->onsetHoldLeft > 0)
                    l->onsetHoldLeft = (l->onsetHoldLeft > nSamples)
                        ? (l->onsetHoldLeft - nSamples) : 0;
                l->gainCur = gEnd;
                /* WP-99e: gainCur und burstGain getrennt in Pass 2 rampen.
                 * Die alte Kopplung (gStart*bgStart -> gEnd*bgEnd) verteilte
                 * einen Burst-Abfall auf den ganzen 128-Sample-Block, sodass
                 * die ersten ~1,3 ms des Resonanzspitzen-Blocks mit 50..100 %
                 * Verstaerkung durchgingen. */
                bStartVal = bgStart;
                bEndVal   = l->burstGain;
            }
        }
        l->rmsInPrev = rmsInRef;
        l->accOut = 0.0;
    }

    /* ---- Pass 2: gStart -> gEnd sample-genau anwenden (klickfrei) ----
     * WP-99e: Der burstGain-Abfall (bEndVal < bStartVal) laeuft jetzt in
     * 8 Samples (~0,17 ms @ 48 kHz) herunter und haelt dann; die Erholung
     * laeuft wie bisher weich ueber den ganzen Block. Damit erreicht die
     * Daempfung die Resonanzspitze, bevor sie hoerbar wird, ohne dass die
     * Blende selbst klickt (C0-stetig, 8 Samples). */
    {
        const int attackN = (nSamples < 8) ? nSamples : 8;
        const int isDrop = (bEndVal < bStartVal) ? 1 : 0;

        for (i = 0; i < nSamples; ++i) {
            const double t = (nSamples > 1)
                ? ((double)(i + 1) / (double)nSamples) : 1.0;
            const double gGain = (nSamples > 1) ? gStart + (gEnd - gStart) * t
                                                : gEnd;
            double bgSample;

            if (isDrop) {
                if (attackN > 1 && i < attackN)
                    bgSample = bStartVal
                             + (bEndVal - bStartVal)
                               * ((double)(i + 1) / (double)attackN);
                else
                    bgSample = bEndVal;
            } else {
                bgSample = (nSamples > 1)
                    ? bStartVal + (bEndVal - bStartVal) * t
                    : bEndVal;
            }

            {
                const double gSample = gGain * bgSample;
                for (ch = 0; ch < l->nChannels; ++ch) {
                    double scaled = l->synBuf[ch][i] * gSample;
                    if (!isfinite(scaled))
                        scaled = 0.0;
                    if (out[ch] != NULL)
                        out[ch][i] = (float)scaled;
                }
            }
        }
    }
}
