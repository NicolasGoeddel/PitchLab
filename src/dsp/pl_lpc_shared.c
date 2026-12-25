/*
 * PitchLab - LPC shared analysis, windowing, Levinson-Durbin & Cepstrum-LPC
 * (WP-121 Stage 3 split from monolithic pl_lpc.c).
 */

#include "pl_lpc_internal.h"

double pl_lpc_preemphasis_alpha(double sampleRate)
{
    if (!(sampleRate > 0.0) || !isfinite(sampleRate))
        sampleRate = 48000.0;
    return exp(-2.0 * PL_LPC_PI * PL_LPC_PREEMPH_FC_HZ / sampleRate);
}

/* C3: Abtastraten-Skala: 1 bis 54 kHz (bit-identisch), 2 bis 108 kHz,
 * 4 darueber. Alle zeitbezogenen Fenster-/Hop-/IR-Groessen skalieren damit. */
int pl_lpc_i_sr_scale(double sampleRate)
{
    if (sampleRate > 108000.0) return 4;
    if (sampleRate > 54000.0)  return 2;
    return 1;
}


/* WP-111: Nominaler Lookahead in Samples (~6,67 ms @ 48 kHz). Reine Mathematik,
 * keine Allokation; einzige Wahrheit fuer Delay-Ring und Latenz. */
int pl_lpc_lookahead_samples(double sampleRate)
{
    int n;
    if (!(sampleRate > 0.0) || !isfinite(sampleRate))
        sampleRate = 48000.0;
    n = (int)lround(sampleRate * PL_LPC_LOOKAHEAD_SEC);
    if (n < 64) n = 64;
    if (n > 2048) n = 2048;
    return n;
}

/* Pre-Emphasis-Betragsgang |1 - preAlpha * e^(-jw)| einmalig vorberechnen
 * (spart alle cos/sqrt im Audio-Pfad). Gemeinsam genutzt von create und
 * update_sr. */
void pl_lpc_i_ceps_destroy(PL_LpcCepsWork** wp);

static void lpc_ceps_build_preemph_lut(PL_LpcCepsWork* w, double sr)
{
    const int n = w->nFft;
    const int n2 = w->n2;
    const double preAlpha = pl_lpc_preemphasis_alpha(sr);
    int k;
    for (k = 0; k <= n2; ++k) {
        const double om = 2.0 * PL_LPC_PI * (double)k / (double)n;
        double h = sqrt(1.0 + preAlpha * preAlpha - 2.0 * preAlpha * cos(om));
        if (h < 1.0e-4)
            h = 1.0e-4;
        w->preH[k]    = (float)h;
        w->invPreH[k] = (float)(1.0 / h);
    }
}

static PL_LpcCepsWork* lpc_ceps_create(double sampleRate)
{
    PL_LpcCepsWork* w;
    double sr = (sampleRate > 0.0 && isfinite(sampleRate)) ? sampleRate : 48000.0;
    const int n = PL_LPC_WIN_SAMPLES * pl_lpc_i_sr_scale(sr);
    const int n2 = n / 2;
    int k;

    w = (PL_LpcCepsWork*)calloc(1, sizeof(*w));
    if (w == NULL)
        return NULL;
    w->nFft = n;
    w->n2 = n2;
    w->preH    = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->invPreH = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->td      = (float*)calloc((size_t)n, sizeof(float));
    w->fd      = (float_complex*)calloc((size_t)(n2 + 1), sizeof(float_complex));
    w->rawMag  = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->env     = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->hannLong = (double*)calloc((size_t)n, sizeof(double));
    w->envCurDb = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->envNewDb = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    if (w->preH == NULL || w->invPreH == NULL || w->td == NULL
        || w->fd == NULL || w->rawMag == NULL || w->env == NULL
        || w->hannLong == NULL || w->envCurDb == NULL || w->envNewDb == NULL
        || !pl_rfft_create(&w->rfft, n)) {
        pl_lpc_i_ceps_destroy(&w);
        return NULL;
    }
    w->formant = pl_formant_create(n, 1);
    if (w->formant == NULL) {
        pl_lpc_i_ceps_destroy(&w);
        return NULL;
    }
    pl_formant_set_sample_rate(w->formant, (float)sr);
    w->sampleRate = sr;

    lpc_ceps_build_preemph_lut(w, sr);
    /* Task 2: asymmetrische Hann-Form (75-%-Spitze) ohne 0,08-Sockel,
     * exakt dieselbe Flankenform wie pl_lpc_i_fill_hamming(). */
    {
        const int peak = (n * 3) / 4;
        for (k = 0; k < n; ++k) {
            double t;
            if (k <= peak)
                t = (peak > 0) ? ((double)k / (double)peak) : 1.0;
            else
                t = (n - 1 > peak)
                    ? ((double)(n - 1 - k) / (double)(n - 1 - peak)) : 0.0;
            w->hannLong[k] = 0.5 * (1.0 - cos(PL_LPC_PI * t));
        }
    }
    return w;
}

void pl_lpc_i_ceps_destroy(PL_LpcCepsWork** wp)
{
    if (wp == NULL || *wp == NULL)
        return;
    pl_rfft_destroy(&(*wp)->rfft);
    pl_formant_destroy(&(*wp)->formant);
    free((*wp)->preH);
    free((*wp)->invPreH);
    free((*wp)->td);
    free((*wp)->fd);
    free((*wp)->rawMag);
    free((*wp)->env);
    free((*wp)->hannLong);
    free((*wp)->envCurDb);
    free((*wp)->envNewDb);
    free(*wp);
    *wp = NULL;
}

static void lpc_ceps_update_sr(PL_LpcCepsWork* w, double sampleRate)
{
    double sr = (sampleRate > 0.0 && isfinite(sampleRate)) ? sampleRate : 48000.0;

    if (w == NULL || w->sampleRate == sr)
        return;
    w->sampleRate = sr;
    if (w->formant != NULL)
        pl_formant_set_sample_rate(w->formant, (float)sr);
    lpc_ceps_build_preemph_lut(w, sr);
}

/* C3: (Neu-)Aufbau des Cepstrum-Arbeitsbereichs passend zu winLen/srScale. */
int pl_lpc_i_ceps_ensure(PL_LpcCepsWork** wp, double sampleRate)
{
    double sr = (sampleRate > 0.0 && isfinite(sampleRate)) ? sampleRate : 48000.0;
    int wantN = PL_LPC_WIN_SAMPLES * pl_lpc_i_sr_scale(sr);

    if (wp == NULL)
        return 0;
    if (*wp == NULL || (*wp)->nFft != wantN) {
        pl_lpc_i_ceps_destroy(wp);
        *wp = lpc_ceps_create(sr);
        return (*wp != NULL) ? 1 : 0;
    }
    lpc_ceps_update_sr(*wp, sr);
    return 1;
}

/* WP-111: Setzt den Cepstrum-Arbeitsbereich auf den Reset-Zustand zurueck. */
void pl_lpc_i_ceps_reset(PL_LpcCepsWork* w)
{
    if (w == NULL)
        return;
    memset(w->envCurDb, 0, (size_t)(w->n2 + 1) * sizeof(float));
    memset(w->envNewDb, 0, (size_t)(w->n2 + 1) * sizeof(float));
    w->envCurValid = 0;
    w->lastErrDb = 0.0;
    w->lastSmoothC = 1.0;
    w->useShortWin = 0;
    w->shortHoldLeft = 0;
    w->winSwitchedToLong = 0;
    w->prevLifterLen = 0;
    w->prevPeakWin = 0;
    w->geomChanged = 0;
    if (w->formant != NULL)
        pl_formant_reset(w->formant);
}

/* WP-111: Bandgrenzen 200..6000 Hz als FFT-Bin-Index. */
static void lpc_ceps_band_bins(int n2, double df, int* lo, int* hi)
{
    int kLo = (int)ceil(200.0 / df);
    int kHi = (int)floor(6000.0 / df);
    if (kLo < 0) kLo = 0;
    if (kHi > n2) kHi = n2;
    if (kHi < kLo) kHi = kLo;
    *lo = kLo;
    *hi = kHi;
}

/* Schreibt die aus der pitch-adaptiven Cepstrum-Huelle abgeleitete
 * Autokorrelation in `acf[0..order]`. Allokationsfrei, Audio-Thread-sicher. */
static void lpc_ceps_refine_acf(PL_LpcCepsWork* w, const double* tmp,
                                int n, int order, double sampleRate,
                                double* acf, int allowLowShelf,
                                int extF0Valid, double extF0Hz, int extVoiced)
{
    const int nFft = w->nFft;
    const int n2   = w->n2;
    const double sr = (sampleRate > 0.0 && isfinite(sampleRate))
                        ? sampleRate : 48000.0;
    const double df = sr / (double)nFft;
    const float* fenv;
    float rawMagMax = 0.0f;
    float fdMagMax = 0.0f;
    float ref;
    int k, bFirst = -1;

    if (w == NULL || w->rfft == NULL || w->formant == NULL || tmp == NULL || acf == NULL)
        return;

    for (k = 0; k < nFft; ++k)
        w->td[k] = (k < n) ? (float)tmp[k] : 0.0f;
    pl_rfft_forward(w->rfft, w->td, w->fd);

    /* Betragsspektrum im Rohbereich (Pre-Emphasis herausgerechnet), damit
     * pl_formant exakt dieselbe Huelle schaetzt wie im Phase Vocoder.
     * Task 1: parallel den Pre-Emphasis-Spitzenpegel merken, damit der
     * lokale Fallback Hamming-Seitenkeulen im Tiefton nicht mit einem echten
     * Teilton verwechselt. */
    for (k = 0; k <= n2; ++k) {
        const float re = crealf(w->fd[k]);
        const float im = cimagf(w->fd[k]);
        const float fm = sqrtf(re * re + im * im);
        const float rm = fm * w->invPreH[k];
        w->rawMag[k] = rm;
        if (k >= 2 && rm > rawMagMax)
            rawMagMax = rm;
        if (k >= 2 && fm > fdMagMax)
            fdMagMax = fm;
    }
    if (!(rawMagMax > 1.0e-9f))
        return;

    /* Task 1: Grundton fuer die pitch-adaptive Geometrie und das kontrollierte
     * Tiefton-Regal. Bevorzugt der externe Detektor; ohne ihn laeuft der
     * gehaertete lokale Fallback (doppelte Schwelle, weiche Obergrenze). */
    {
        float f0Est = 0.0f;
        if (extF0Valid != 0) {
            if (extVoiced != 0 && isfinite(extF0Hz) && extF0Hz >= 40.0) {
                f0Est = (float)extF0Hz;
                bFirst = (int)lround(extF0Hz / df);
                if (bFirst < 2)
                    bFirst = 2;
                if (bFirst > n2 - 1)
                    bFirst = n2 - 1;
            } else {
                /* Unvoiced (Zischlaut/Atem): feste Geometrie, kein Shelf. */
                f0Est = 0.0f;
                bFirst = -1;
            }
        } else {
            for (k = 2; k < n2; ++k) {
                if ((double)k * df < 60.0)
                    continue;
                if (w->rawMag[k] >= rawMagMax * PL_LPC_CEPS_FALLBACK_RAW_REL
                    && w->rawMag[k] * w->preH[k]
                           >= fdMagMax * PL_LPC_CEPS_FALLBACK_PRE_REL
                    && w->rawMag[k] >= w->rawMag[k - 1]
                    && w->rawMag[k] >= w->rawMag[k + 1]) {
                    bFirst = k;
                    break;
                }
            }
            f0Est = (bFirst > 0) ? (float)((double)bFirst * df) : 0.0f;
            if (f0Est > PL_LPC_CEPS_FALLBACK_MAX_F0) {
                f0Est = 0.0f;
                bFirst = -1;
            }
        }
        pl_formant_set_f0(w->formant, f0Est);
        {
            const int curLifter = pl_formant_lifter_len(w->formant);
            const int curPeak   = pl_formant_peak_win(w->formant);
            w->geomChanged = (w->prevLifterLen > 0
                              && (curLifter != w->prevLifterLen
                                  || curPeak != w->prevPeakWin)) ? 1 : 0;
            w->prevLifterLen = curLifter;
            w->prevPeakWin   = curPeak;
        }
    }
    pl_formant_estimate(w->formant, 0, w->rawMag);
    fenv = pl_formant_envelope(w->formant, 0);
    if (fenv == NULL)
        return;

    ref = pl_formant_envelope_scale(w->formant, 0);
    for (k = 0; k <= n2; ++k)
        w->env[k] = fenv[k];

    /* Kontrolliertes Tiefton-Regal unter dem tiefsten Teilton: haelt den
     * Bass straff und voll, verhindert aber das 50-Hz-De-Emphasis-Droehnen.
     * WP-111: nur bei Down-Pitch/unisono (allowLowShelf); beim Up-Pitch
     * entfaellt der -9-dB-Deckel wie im Phase Vocoder. */
    if (allowLowShelf && bFirst > 1 && ref > 1.0e-9f) {
        float shelf = w->env[bFirst];
        const float cap = ref * PL_LPC_CEPS_SHELF_CAP_REL;
        if (shelf > cap)
            shelf = cap;
        for (k = 0; k < bFirst; ++k) {
            const double fHz = (double)k * df;
            const float roll = (fHz < PL_LPC_CEPS_ROLL_HZ)
                               ? (float)(fHz / PL_LPC_CEPS_ROLL_HZ) : 1.0f;
            float tgt = shelf * roll;
            if (tgt < ref * 1.0e-4f)
                tgt = ref * 1.0e-4f;
            w->env[k] = tgt;
        }
    }

    /* WP-111: normierte (mean-zero) dB-Huelle im Band 200..6000 Hz und
     * Huellen-Fehler gegen den letzten gueltigen Stand. */
    {
        const double refd = (ref > 1.0e-12f) ? (double)ref : 1.0;
        double mean = 0.0;
        int kLo, kHi, cnt;
        lpc_ceps_band_bins(n2, df, &kLo, &kHi);
        for (k = 0; k <= n2; ++k) {
            double e = (double)w->env[k] / refd;
            if (e < 1.0e-4)
                e = 1.0e-4;
            w->envNewDb[k] = (float)(20.0 * log10(e));
        }
        cnt = kHi - kLo + 1;
        if (cnt < 1) cnt = 1;
        for (k = kLo; k <= kHi; ++k)
            mean += (double)w->envNewDb[k];
        mean /= (double)cnt;
        for (k = 0; k <= n2; ++k)
            w->envNewDb[k] = (float)((double)w->envNewDb[k] - mean);
        if (w->envCurValid) {
            double sum = 0.0;
            for (k = kLo; k <= kHi; ++k) {
                const double d = (double)w->envNewDb[k]
                               - (double)w->envCurDb[k];
                sum += d * d;
            }
            w->lastErrDb = sqrt(sum / (double)cnt);
        } else {
            w->lastErrDb = 0.0;
        }
    }

    /* Huelle zurueck in den Pre-Emphasis-Raum ueberfuehren, damit 1/A * DeEmph
     * exakt der rohen Cepstrum-Huelle entspricht; |E_pre|^2 -> IRFFT -> ACF. */
    {
        const double flBase = (double)ref * PL_LPC_CEPS_FLOOR_REL;
        for (k = 0; k <= n2; ++k) {
            double e = (double)w->env[k];
            double ePre;
            if (e < flBase)
                e = flBase;
            ePre = e * (double)w->preH[k];
            w->fd[k] = cmplxf((float)(ePre * ePre), 0.0f);
        }
    }

    pl_rfft_backward(w->rfft, w->fd, w->td);
    if (isfinite(w->td[0]) && w->td[0] > 1.0e-18f) {
        for (k = 0; k <= order; ++k)
            acf[k] = (double)w->td[k];
        acf[0] *= (1.0 + PL_LPC_CEPS_WNC);
        acf[0] += PL_LPC_EPS;
    }
}


int pl_lpc_i_clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int lpc_is_finite_d(double x)
{
    return isfinite(x) ? 1 : 0;
}

/* ---- Koeffizienten auf Identitaet (kein Whitening) ---------------------- */
void pl_lpc_i_identity(double* a)
{
    int k;
    for (k = 0; k <= PL_LPC_ORDER; ++k)
        a[k] = 0.0;
}

/* WP-108: Freeze LPC reflection updates during silence/room-noise pauses so
 * microphone noise (-67..-52 dBFS) does not flatten kCur before the next
 * vocal onset. Never blocks the initial cold-start estimate (!kValid) and
 * preserves a -66 dBFS floor for quiet synthetic signals (rmsInPeak < 0.006). */
int pl_lpc_i_is_paused(double blockRms, double rmsIn,
                         double rmsInPeak, int kValid)
{
    const double gate = (rmsInPeak < 0.006) ? 0.0005 : PL_LPC_PAUSE_FREEZE_RMS;
    const double lvl  = (blockRms > rmsIn) ? blockRms : rmsIn;
    if (!kValid)
        return 0;
    return (lvl < gate) ? 1 : 0;
}

/* Paket F.1b / WP-108: Block-Einsatzdetektor fuer beschleunigte k-Glaettung
 * (~8 ms waehrend eines 80-ms-Einsatzfensters nach Pause, Pegelsprung oder
 * stimmlos->stimmhaft-Wechsel). Der Vergleich laeuft gegen die 20-ms-EMA
 * rmsIn statt gegen den Einzelblock, damit tiefe Glottispulse auf ruhigen
 * 70..130-Hz-Stimmen nicht jeden Periodenblock als neuen Onset werten. */
void pl_lpc_i_onset_track_block(double blockRms, double rmsIn,
                                  int nSamples, double sampleRate,
                                  int winLen, int updSamples,
                                  int* kOnsetBoostLeft,
                                  double* rmsPrevBlock,
                                  int* wasQuiet, int* wasDeepSilence,
                                  int* snapNextEst, int* onsetAge)
{
    const int boostSamples = (int)(PL_LPC_ONSET_BOOST_SEC * sampleRate);

    if (blockRms < 0.0018) /* < -55 dBFS: tiefe Stille */
        *wasDeepSilence = 1;
    if (rmsIn < PL_LPC_GAIN_ACTIVE_RMS) /* < -50 dBFS (20 ms EMA) */
        *wasQuiet = 1;

    if (blockRms >= 0.004) {
        if (*wasQuiet) {
            if (*kOnsetBoostLeft < boostSamples)
                *kOnsetBoostLeft = boostSamples;
            *snapNextEst = 1;
            *wasDeepSilence = 0;
            *wasQuiet = 0;
            *onsetAge = 0;
        } else if (rmsIn > 0.0 && blockRms > 3.5 * rmsIn) {
            /* Compare against 20 ms EMA rmsIn (not single-block rmsPrevBlock)
             * so steady 70..130 Hz glottal pulses do not re-trigger every period. */
            if (*kOnsetBoostLeft < boostSamples)
                *kOnsetBoostLeft = boostSamples;
            *onsetAge = 0;
        } else if (*onsetAge >= 0 && *onsetAge < winLen * 2) {
            *onsetAge += (nSamples > 0) ? nSamples : updSamples;
        }
    } else {
        *onsetAge = -1;
    }
    *rmsPrevBlock = blockRms;
}

void pl_lpc_i_smooth_reflection(double* kCur, int* kValid,
                                  const double* kNew, int order,
                                  int updSamples, double sampleRate,
                                  int* kOnsetBoostLeft, int* snapNextEst,
                                  int onsetAge)
{
    double smoothMs = PL_LPC_KSMOOTH_MS;
    double c;
    int k2;

    if (!(*kValid)) {
        for (k2 = 0; k2 <= order; ++k2)
            kCur[k2] = kNew[k2];
        *kValid = 1;
        *snapNextEst = 0;
        return;
    }

    if (*snapNextEst) {
        const int snapDelay = (int)(PL_LPC_SNAP_DELAY_SEC * sampleRate + 0.5);
        if (onsetAge >= snapDelay) {
            for (k2 = 1; k2 <= order; ++k2)
                kCur[k2] = kNew[k2];
            *snapNextEst = 0;
            return;
        }
        /* Keep snapNextEst armed until real attack energy fills the window;
         * fall through to fast onset smoothing in the meantime. */
    }

    if (*kOnsetBoostLeft > 0)
        smoothMs = PL_LPC_KSMOOTH_ONSET_MS;

    c = 1.0 - exp(-(double)updSamples / (smoothMs * 0.001 * sampleRate));
    for (k2 = 1; k2 <= order; ++k2)
        kCur[k2] += (kNew[k2] - kCur[k2]) * c;
}

/* WP-111: Fehlergesteuerte Reflexions-Glaettung fuer Cepstrum LPC.
 * Bei ruhigen Vokalen bleibt die Zeitkonstante bei 30 ms; steigt der
 * Huellen-Fehler (schnelle Formantbewegung), rampt sie logarithmisch auf
 * 1,5 ms (Lookahead aus) bzw. 1,0 ms (Lookahead an) herunter. Die
 * dB-Huellkurve wird mit exakt demselben Koeffizienten nachgefuehrt. */
void pl_lpc_i_smooth_reflection_ceps(double* kCur, int* kValid,
                                       const double* kNew, int order,
                                       int updSamples, double sampleRate,
                                       PL_LpcCepsWork* ceps,
                                       int lookaheadEnabled)
{
    double t, fastMs, tauMs, c, effErr;
    int k2;

    if (ceps == NULL)
        return;
    if (!(*kValid)) {
        for (k2 = 0; k2 <= order; ++k2)
            kCur[k2] = kNew[k2];
        *kValid = 1;
        memcpy(ceps->envCurDb, ceps->envNewDb,
               (size_t)(ceps->n2 + 1) * sizeof(float));
        ceps->envCurValid = 1;
        ceps->lastSmoothC = 1.0;
        return;
    }

    /* Task 3: Nach dem Rueckwechsel SHORT -> LONG die Huellkurve neu
     * verankern, damit der statische Breitenunterschied der Fenster nicht
     * sofort wieder in SHORT zurueckschaltet oder die Glaettung auf 1,5 ms
     * reisst. Ein kleiner, selbst erzeugter Geometriesprung (peakWin/
     * lifterLen = +-1 Bin) wird gedaempft; grosse Vokal-/Konsonant-Spruenge
     * (>= 4 dB) bleiben unveraendert. */
    effErr = ceps->lastErrDb;
    if (ceps->winSwitchedToLong != 0) {
        memcpy(ceps->envCurDb, ceps->envNewDb,
               (size_t)(ceps->n2 + 1) * sizeof(float));
        ceps->lastErrDb = 0.0;
        ceps->winSwitchedToLong = 0;
        effErr = 0.0;
    } else if (ceps->geomChanged && effErr < PL_LPC_CEPS_ERR_HI_DB) {
        effErr *= 0.5;
    }
    t = (effErr - PL_LPC_CEPS_ERR_LO_DB)
        / (PL_LPC_CEPS_ERR_HI_DB - PL_LPC_CEPS_ERR_LO_DB);
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    fastMs = lookaheadEnabled ? PL_LPC_CEPS_SMOOTH_FAST_LA
                              : PL_LPC_CEPS_SMOOTH_FAST_0MS;
    tauMs = exp(log(PL_LPC_CEPS_SMOOTH_STEADY_MS) * (1.0 - t)
                + log(fastMs) * t);
    c = 1.0 - exp(-(double)updSamples
                  / (tauMs * 0.001 * sampleRate));
    for (k2 = 1; k2 <= order; ++k2)
        kCur[k2] += (kNew[k2] - kCur[k2]) * c;

    {
        const int nFft = ceps->nFft;
        const int n2 = ceps->n2;
        const double sr = (sampleRate > 0.0 && isfinite(sampleRate))
                            ? sampleRate : 48000.0;
        const double df = sr / (double)nFft;
        int kLo, kHi, k;
        lpc_ceps_band_bins(n2, df, &kLo, &kHi);
        if (!ceps->envCurValid) {
            memcpy(ceps->envCurDb, ceps->envNewDb,
                   (size_t)(ceps->n2 + 1) * sizeof(float));
            ceps->envCurValid = 1;
        } else {
            for (k = kLo; k <= kHi; ++k) {
                ceps->envCurDb[k] += (float)(
                    ((double)ceps->envNewDb[k] - (double)ceps->envCurDb[k])
                    * c);
            }
        }
    }
    ceps->lastSmoothC = c;
}

/* ---- Levinson-Durbin --------------------------------------------------- */
/* Loest aus der Autokorrelation die Praediktor-Koeffizienten a[1..order].
 * `kOut` (optional, order+1 Werte) erhaelt die Reflexionskoeffizienten; sie
 * sind die Groesse, die sich gefahrlos ueber die Zeit glaetten laesst: Jeder
 * liegt im Einheitskreis, und jede konvexe Mischung zweier Werte aus (-1,1)
 * liegt wieder dort. Die daraus rekonstruierten Filter sind damit garantiert
 * stabil - anders als bei einer Glaettung der a_k direkt.
 * Rueckgabe 1 = brauchbare Loesung, 0 = Identitaet (still/entartet). */
int pl_lpc_i_levinson(const double* r, double* a, int order, double* kOut)
{
    double tmp[PL_LPC_ORDER + 1];
    double err = r[0];
    int i, j;

    pl_lpc_i_identity(a);
    if (kOut != NULL) {
        for (i = 0; i <= order; ++i)
            kOut[i] = 0.0;
    }
    if (!(err > PL_LPC_EPS) || !lpc_is_finite_d(err))
        return 0;

    for (i = 1; i <= order; ++i) {
        double acc = r[i];
        double k;

        for (j = 1; j < i; ++j)
            acc -= a[j] * r[i - j];

        k = acc / err;
        if (!lpc_is_finite_d(k)) {
            pl_lpc_i_identity(a);
            return 0;
        }
        /* Notbremse: Reflexionskoeffizient muss im Einheitskreis bleiben. */
        if (k > 0.999)  k = 0.999;
        if (k < -0.999) k = -0.999;
        if (kOut != NULL)
            kOut[i] = k;

        memcpy(tmp, a, sizeof(double) * (size_t)(i));
        a[i] = k;
        for (j = 1; j < i; ++j)
            a[j] = tmp[j] - k * tmp[i - j];

        err *= (1.0 - k * k);
        if (!(err > PL_LPC_EPS)) {
            /* Kein weiterer Gewinn: Rest auf 0 setzen. */
            for (j = i + 1; j <= order; ++j)
                a[j] = 0.0;
            break;
        }
    }

    {
        double scale = fabs(a[1]);
        for (i = 2; i <= order; ++i)
            if (fabs(a[i]) > scale)
                scale = fabs(a[i]);
        if (!lpc_is_finite_d(scale) || scale > PL_LPC_MAX_COEF) {
            pl_lpc_i_identity(a);
            return 0;
        }
    }
    return 1;
}

/* ---- Filter aus (geglaetteten) Reflexionskoeffizienten ----------------- */
/* Baut A(z) = 1 - sum a[k] z^-k aus den Reflexionskoeffizienten k[1..order]
 * (step-up-Rekursion, Umkehrung der Levinson-Schritte). */
void pl_lpc_i_from_reflection(const double* k, double* a, int order)
{
    double cur[PL_LPC_ORDER + 1];
    int i, j;

    for (i = 0; i <= order; ++i)
        cur[i] = 0.0;
    cur[0] = 1.0;

    for (i = 1; i <= order; ++i) {
        double next[PL_LPC_ORDER + 1];
        for (j = 0; j <= order; ++j)
            next[j] = cur[j];
        next[i] = k[i];
        for (j = 1; j < i; ++j)
            next[j] = cur[j] - k[i] * cur[i - j];
        memcpy(cur, next, sizeof(double) * (size_t)(order + 1));
    }
    memcpy(a, cur, sizeof(double) * (size_t)(order + 1));
    /* Restliche Koeffizienten bis zur Maximalordnung deterministisch auf 0
     * setzen: Aufrufer kopieren stets PL_LPC_ORDER + 1 Elemente und duerfen
     * bei kleiner Ordnung keine uninitialisierten Stack-Werte weiterreichen. */
    for (i = order + 1; i <= PL_LPC_ORDER; ++i)
        a[i] = 0.0;
}

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
/* Paket S.2, Fix 1: exaktes Vorhersagefehler-Leistungsverhaeltnis
 * prod(1 - k[i]^2) fuer ein Allpol-Filter der Ordnung `order`. Der RMS-Gewinn
 * von 1/A(z) ist proportional zu 1/sqrt(prod(1-k^2)); damit ist
 *   G_src / G_tgt = sqrt(eTgt / eSrc).
 * `gammaMix` ist die gemeinsame Pol-Daempfung (gamma*mix): sie verkleinert den
 * wirksamen Reflexionskoeffizienten zu k_i*gamma^i, was hier als gw = gamma^(2i)
 * auf k_i^2 eingeht. Rein analytisch, O(order), kein Zustand, allokationsfrei. */
double pl_lpc_i_pred_err_prod(const double* k, int order, double gammaMix)
{
    double prod = 1.0;
    double g2 = gammaMix * gammaMix;
    double gp = g2;
    int i;

    if (!isfinite(g2) || g2 <= 0.0)
        g2 = 1.0;
    gp = g2;
    for (i = 1; i <= order; ++i) {
        double ki = k[i];
        double k2 = ki * ki * gp;
        if (k2 > 0.998) k2 = 0.998;
        prod *= (1.0 - k2);
        gp *= g2;
    }
    return (prod > 1.0e-9) ? prod : 1.0e-9;
}
#endif

/* ---- WP-75: Ziel-k aus dem neuronalen Formant-Mapping ------------------- */
/* Ersetzt die ersten PL_FNN_K_COUNT Reflexionskoeffizienten durch die
 * Netzvorhersage (im Modul auf |k| <= 0,999 geklemmt und zeitlich geglaettet);
 * die hoeheren Koeffizienten bleiben unveraendert, die Ordnung bleibt 64.
 * `nSamples` ist die Zeit seit dem letzten Aufruf und steuert die Glaettung.
 * Allokationsfrei, deterministisch. */

double pl_lpc_i_window_fill(const float* winCh, const double* hamming,
                              int winPos, int n, double* tmp)
{
    const int first = n - winPos;
    int i;
    double energy = 0.0;

    for (i = 0; i < first; ++i) {
        const double v = (double)winCh[winPos + i] * hamming[i];
        tmp[i] = v;
        energy += v * v;
    }
    for (i = 0; i < winPos; ++i) {
        const double v = (double)winCh[i] * hamming[first + i];
        tmp[first + i] = v;
        energy += v * v;
    }
    return energy;
}

/* C4: Defensive Mono-Summen-Fensterung fuer nChannels >= 2 (0.5*(ch0+ch1)). */
double pl_lpc_i_window_fill_mono_sum(const float* win0, const float* win1,
                                       const double* hamming, int winPos,
                                       int n, double* tmp)
{
    const int first = n - winPos;
    int i;
    double energy = 0.0;

    for (i = 0; i < first; ++i) {
        const double v = 0.5 * ((double)win0[winPos + i]
                              + (double)win1[winPos + i]) * hamming[i];
        tmp[i] = v;
        energy += v * v;
    }
    for (i = 0; i < winPos; ++i) {
        const double v = 0.5 * ((double)win0[i] + (double)win1[i])
                       * hamming[first + i];
        tmp[first + i] = v;
        energy += v * v;
    }
    return energy;
}

/* SIMD-Autokorrelation plus WNC/EPS und optional Cepstrum-Verfeinerung. */
void pl_lpc_i_autocorr_tail(int order, double* acf, int cepstrumEnabled,
                              PL_LpcCepsWork* ceps, double sampleRate,
                              const double* tmp, int allowLowShelf,
                              int winLen, int extF0Valid, double extF0Hz,
                              int extVoiced)
{
    pl_simd_autocorr_f64(tmp, winLen, order, acf);
    acf[0] *= (1.0 + PL_LPC_WNC);
    acf[0] += PL_LPC_EPS;
    if (cepstrumEnabled && ceps != NULL)
        lpc_ceps_refine_acf(ceps, tmp, winLen, order,
                            sampleRate, acf, allowLowShelf,
                            extF0Valid, extF0Hz, extVoiced);
}

/* WP-111/Task 3: Adaptive Fensterwahl nur fuer Cepstrum LPC mit Hysterese.
 * Classic LPC und NN-Modelle (cepstrumEnabled == 0) verwenden unveraendert
 * `hamming` (bit-identisch). */
const double* pl_lpc_i_ceps_select_window(int cepstrumEnabled,
                                            PL_LpcCepsWork* ceps,
                                            const double* hamming,
                                            const double* hammingShort0,
                                            const double* hammingShortLA,
                                            int lookaheadEnabled)
{
    if (!cepstrumEnabled || ceps == NULL)
        return hamming;
    if (!ceps->envCurValid)
        return (ceps->hannLong != NULL) ? ceps->hannLong : hamming;

    ceps->winSwitchedToLong = 0;
    if (!ceps->useShortWin) {
        if (ceps->lastErrDb >= PL_LPC_CEPS_SHORT_ON_DB) {
            ceps->useShortWin   = 1;
            ceps->shortHoldLeft = PL_LPC_CEPS_SHORT_HOLD_UPD;
        }
    } else {
        if (ceps->lastErrDb >= PL_LPC_CEPS_SHORT_OFF_DB) {
            ceps->shortHoldLeft = PL_LPC_CEPS_SHORT_HOLD_UPD;
        } else if (ceps->shortHoldLeft > 0) {
            ceps->shortHoldLeft--;
        }
        if (ceps->shortHoldLeft <= 0
            && ceps->lastErrDb < PL_LPC_CEPS_SHORT_OFF_DB) {
            ceps->useShortWin       = 0;
            ceps->winSwitchedToLong = 1;
        }
    }
    if (ceps->useShortWin)
        return lookaheadEnabled ? hammingShortLA : hammingShort0;
    return (ceps->hannLong != NULL) ? ceps->hannLong : hamming;
}

/* Daempft einen Praediktor-Satz mit gk, gk^2, ... (gemeinsame BWE/Mix-Kette).
 * aOut[0] bleibt unberuehrt; die Aufrufer setzen es wie bisher auf 1.0. */
void pl_lpc_i_damp_coefs(const double* aIn, double* aOut, int order,
                           double gkBase)
{
    double gk = gkBase;
    int k;
    for (k = 1; k <= order; ++k) {
        aOut[k] = aIn[k] * gk;
        gk *= gkBase;
    }
}

/* ---- Autokorrelation des gefensterten Analyseblocks -------------------- */

int pl_lpc_i_sync_coefs_shared(PL_Lpc* l, long long want)
{
    PL_LpcShared* s = l->shared;

    if (s == NULL)
        return 0;
    return pl_lpc_i_sync_history_cursor(s->histTime, s->histPos,
                                   &l->sharedCoefIdx, want);
}

/* Ungedaempften Satz aus dem gemeinsamen Verlauf holen und mit der EIGENEN
 * Bandwidth Expansion und Praegestaerke daempfen. Die Impulsantwort-Stauchung
 * (formantShift) baut spaeter auf diesem privaten, gedaempften Satz auf -
 * eine gestauchte Antwort wird nie zwischen Stimmen geteilt. */
void pl_lpc_i_apply_coefs_shared(PL_Lpc* l, double* aOut)
{
    PL_LpcShared* s = l->shared;
    const double* base;

    if (s == NULL) {
        pl_lpc_i_apply_coefs(l, aOut);
        return;
    }
    base = (l->sharedCoefIdx >= 0) ? s->aHist[l->sharedCoefIdx] : s->aCur;
    aOut[0] = 1.0;
    pl_lpc_i_damp_coefs(base, aOut, l->order,
                   l->gammaCur * pl_lpc_mix_curve(l->mixCur));
    l->bweGain = 1.0;
}

/* ---- Gemeinsame Analyse: Autokorrelation und Speichern ----------------- */
static int lpc_shared_autocorrelation(PL_LpcShared* s, int ch)
{
    const double* win = pl_lpc_i_ceps_select_window(
        s->cepstrumEnabled, s->ceps, s->hamming,
        s->hammingShort0, s->hammingShortLA, s->lookaheadEnabled);
    double energy;
    int k;

    /* C4: nChannels == 1 exakt wie bisher; >= 2 einmalige Mono-Summen-Analyse. */
    if (s->nChannels >= 2 && s->win[0] != NULL && s->win[1] != NULL)
        energy = pl_lpc_i_window_fill_mono_sum(s->win[0], s->win[1], win,
                                          s->winPos, s->winLen, s->tmp);
    else
        energy = pl_lpc_i_window_fill(s->win[ch], win, s->winPos, s->winLen,
                                 s->tmp);

    if (!(energy > 1.0e-9) || s->winFill < s->winLen) {
        for (k = 0; k <= PL_LPC_ORDER; ++k)
            s->acf[k] = 0.0;
        return 0;
    }
    /* WP-75: kein Lag-Window mehr - siehe Begruendung bei PL_LPC_WNC. */
    pl_lpc_i_autocorr_tail(s->order, s->acf, s->cepstrumEnabled, s->ceps,
                      s->sampleRate, s->tmp, s->allowLowShelf, s->winLen,
                      s->extF0Valid, s->extF0Hz, s->extVoiced);
    return 1;
}

static void lpc_shared_store(PL_LpcShared* s, const double* a)
{
    const int pos = s->histPos;
    memcpy(s->aHist[pos], a, sizeof(double) * (PL_LPC_ORDER + 1));
    memcpy(s->kHist[pos], s->kCur, sizeof(double) * (PL_LPC_ORDER + 1));
    s->rmsHist[pos] = s->rmsIn;
    s->rmsBurstHist[pos] = s->rmsInBurst;
    s->kValidHist[pos] = (unsigned char)(s->kValid ? 1 : 0);
    s->histTime[pos] = s->tAbs;
    s->histPos = (pos + 1) % PL_LPC_HISTORY;
}

PL_LpcShared* pl_lpc_shared_create(int channels, double sampleRate, int maxBlock)
{
    PL_LpcShared* s = (PL_LpcShared*)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;
    if (!pl_lpc_shared_prepare(s, sampleRate, channels, maxBlock)) {
        free(s);
        return NULL;
    }
    return s;
}

void pl_lpc_shared_destroy(PL_LpcShared** sp)
{
    if (sp == NULL || *sp == NULL)
        return;
    pl_lpc_i_ceps_destroy(&(*sp)->ceps);
    free((*sp)->win[0]);
    free((*sp)->win[1]);
    free((*sp)->tmp);
    free((*sp)->hamming);
    free((*sp)->hammingShort0);
    free((*sp)->hammingShortLA);
    free(*sp);
    *sp = NULL;
}

/* WP-108: Right-weighted 75 %-peak raised-cosine window (Hamming 0.08
 * pedestal). Keeps full 2048-sample bass resolution and exact analyze/
 * synthesize pairing while shifting window center of gravity from ~21.3 ms
 * to ~12.8 ms behind the write head (0 ms extra latency, 0 % extra CPU). */
void pl_lpc_i_fill_hamming(double* dst, int n)
{
    const int peak = (n * 3) / 4;
    int i;
    for (i = 0; i < n; ++i) {
        double t;
        if (i <= peak)
            t = (peak > 0) ? ((double)i / (double)peak) : 1.0;
        else
            t = (n - 1 > peak) ? ((double)(n - 1 - i) / (double)(n - 1 - peak)) : 0.0;
        dst[i] = 0.08 + 0.92 * 0.5 * (1.0 - cos(PL_LPC_PI * t));
    }
}

/* WP-111: Rechtsbuendiges Kurzfenster (winLen Samples) innerhalb eines
 * totalN-Feldes, Null vor der Fensterflanke; Spitze bei peakFrac. */
void pl_lpc_i_fill_window_right(double* dst, int totalN, int winLen,
                                  double peakFrac)
{
    int i;
    int peak;
    if (dst == NULL || totalN <= 0 || winLen <= 0 || winLen > totalN)
        return;
    for (i = 0; i < totalN - winLen; ++i)
        dst[i] = 0.0;
    peak = (int)((double)winLen * peakFrac);
    if (peak < 0) peak = 0;
    if (peak > winLen - 1) peak = winLen - 1;
    for (i = 0; i < winLen; ++i) {
        double t;
        if (i <= peak)
            t = (peak > 0) ? ((double)i / (double)peak) : 1.0;
        else
            t = (winLen - 1 > peak)
                ? ((double)(winLen - 1 - i) / (double)(winLen - 1 - peak))
                : 0.0;
        dst[totalN - winLen + i] = 0.5 * (1.0 - cos(PL_LPC_PI * t));
    }
}

int pl_lpc_shared_prepare(PL_LpcShared* s, double sampleRate, int channels,
                          int maxBlock)
{
    int ch;
    int scale, winLen, shortWin, updSamples;
    if (s == NULL)
        return 0;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    channels = pl_lpc_i_clamp_int(channels, 1, 2);
    scale = pl_lpc_i_sr_scale(sampleRate);
    winLen = PL_LPC_WIN_SAMPLES * scale;
    shortWin = PL_LPC_CEPS_SHORT_WIN * scale;
    updSamples = PL_LPC_UPDATE_SAMPLES * scale;
    if (maxBlock <= 0)
        maxBlock = updSamples;

    for (ch = 0; ch < 2; ++ch) {
        free(s->win[ch]);
        s->win[ch] = NULL;
    }
    free(s->tmp); s->tmp = NULL;
    free(s->hamming); s->hamming = NULL;
    free(s->hammingShort0); s->hammingShort0 = NULL;
    free(s->hammingShortLA); s->hammingShortLA = NULL;

    s->sampleRate = sampleRate;
    s->preAlpha = pl_lpc_preemphasis_alpha(sampleRate);
    s->nChannels  = channels;
    s->maxBlock   = maxBlock;
    s->srScale = scale;
    s->winLen = winLen;
    s->shortWin = shortWin;
    s->updSamples = updSamples;
    if (s->order < 4 || s->order > PL_LPC_ORDER)
        s->order = PL_LPC_ORDER;

    for (ch = 0; ch < channels; ++ch)
        s->win[ch] = (float*)calloc((size_t)winLen, sizeof(float));
    s->tmp = (double*)calloc((size_t)winLen, sizeof(double));
    s->hamming = (double*)calloc((size_t)winLen, sizeof(double));
    s->hammingShort0 = (double*)calloc((size_t)winLen, sizeof(double));
    s->hammingShortLA = (double*)calloc((size_t)winLen, sizeof(double));
    if (s->win[0] == NULL || (channels > 1 && s->win[1] == NULL)
        || s->tmp == NULL || s->hamming == NULL
        || s->hammingShort0 == NULL || s->hammingShortLA == NULL
        || !pl_lpc_i_ceps_ensure(&s->ceps, sampleRate)) {
        for (ch = 0; ch < 2; ++ch) {
            free(s->win[ch]);
            s->win[ch] = NULL;
        }
        free(s->tmp); s->tmp = NULL;
        free(s->hamming); s->hamming = NULL;
        free(s->hammingShort0); s->hammingShort0 = NULL;
        free(s->hammingShortLA); s->hammingShortLA = NULL;
        s->prepared = 0;
        return 0;
    }
    pl_lpc_i_fill_hamming(s->hamming, winLen);
    pl_lpc_i_fill_window_right(s->hammingShort0, winLen, shortWin, 0.75);
    pl_lpc_i_fill_window_right(s->hammingShortLA, winLen, shortWin, 0.68);
    s->prepared = 1;
    pl_lpc_shared_reset(s);
    return 1;
}

void pl_lpc_shared_reset(PL_LpcShared* s)
{
    int ch, i;
    if (s == NULL || !s->prepared)
        return;
    for (ch = 0; ch < 2; ++ch) {
        if (s->win[ch] != NULL)
            memset(s->win[ch], 0, (size_t)s->winLen * sizeof(float));
        s->preState[ch] = 0.0;
    }
    for (i = 0; i <= PL_LPC_ORDER; ++i) {
        s->kCur[i] = 0.0;
        s->aCur[i] = 0.0;
    }
    s->kValid = 0;
    s->kOnsetBoostLeft = 0;
    s->rmsPrevBlock = 0.0;
    s->wasQuiet = 1;
    s->wasDeepSilence = 1;
    s->snapNextEst = 0;
    s->blockRmsCur = 0.0;
    s->onsetAge = -1;
    s->rmsIn  = 0.0;
    s->rmsInBurst = 0.0;
    s->rmsInPeak = 0.0;
    for (i = 0; i < PL_LPC_HISTORY; ++i) {
        int j;
        for (j = 0; j <= PL_LPC_ORDER; ++j) {
            s->aHist[i][j] = 0.0;
            s->kHist[i][j] = 0.0;
        }
        s->rmsHist[i] = 0.0;
        s->rmsBurstHist[i] = 0.0;
        s->kValidHist[i] = 0;
        s->histTime[i] = -1;
    }
    s->histPos = 0;
    s->winPos  = 0;
    s->winFill = 0;
    s->tAbs    = 0;
    s->updLeft = s->winLen;
    s->lastActive = 0;
    /* WP-111: Lookahead-Flag ueberlebt reset(); Low-Shelf-Default down-safe. */
    s->allowLowShelf = 1;
    s->extF0Hz = 0.0;
    s->extVoiced = 0;
    s->extF0Valid = 0;
    pl_lpc_i_ceps_reset(s->ceps);
}

void pl_lpc_shared_set_order(PL_LpcShared* s, int order)
{
    if (s == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    s->order = order;
}

int pl_lpc_shared_get_order(const PL_LpcShared* s)
{
    return (s != NULL) ? s->order : PL_LPC_ORDER;
}

void pl_lpc_shared_set_delay(PL_LpcShared* s, int delaySamples)
{
    if (s == NULL)
        return;
    if (delaySamples < 0)
        delaySamples = 0;
    s->delay = delaySamples;
}

int pl_lpc_shared_get_delay(const PL_LpcShared* s)
{
    return (s != NULL) ? s->delay : 0;
}

long long pl_lpc_shared_time(const PL_LpcShared* s)
{
    return (s != NULL) ? s->tAbs : 0;
}

int pl_lpc_shared_window_full(const PL_LpcShared* s)
{
    if (s == NULL)
        return 0;
    return (s->winFill >= s->winLen) ? 1 : 0;
}

int pl_lpc_shared_last_active(const PL_LpcShared* s)
{
    return (s != NULL) ? s->lastActive : 0;
}

void pl_lpc_shared_process(PL_LpcShared* s, const float* const* in,
                           int nChannels, int nSamples)
{
    int i, ch;

    if (s == NULL || !s->prepared || nSamples <= 0)
        return;
    if (nSamples > s->maxBlock)
        nSamples = s->maxBlock;
    if (nChannels > s->nChannels)
        nChannels = s->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    /* Verzoegerungsrichtige Eingangs-RMS-Huelle (20 ms Tau, identisch zu rmsOut)
     * VOR dem Speichern im Verlauf nachfuehren. */
    {
        double blockRms = 0.0;
        const double cIn = 1.0 - exp(-(double)nSamples / (0.020 * s->sampleRate));
        /* WP-104: 15-ms-Peak-Hold parallel zu rmsIn. Ein Glottis-Puls auf
         * 70..130 Hz ist innerhalb eines 2,67-ms-Blocks legitim 2,2..2,5x
         * lauter als der 20-ms-Mittelwert; die Burst-Sperre soll nur echte
         * Pegelspruenge gegen die KUERZLICH gehoerte Spitze pruefen. */
        const double cPk = 1.0 - exp(-(double)nSamples / (0.015 * s->sampleRate));
        if (in != NULL && in[0] != NULL) {
            double acc = 0.0;
            if (s->nChannels >= 2 && nChannels >= 2 && in[1] != NULL) {
                for (i = 0; i < nSamples; ++i) {
                    const double raw0 = (double)in[0][i];
                    const double raw1 = (double)in[1][i];
                    const double v0 = isfinite(raw0) ? raw0 : 0.0;
                    const double v1 = isfinite(raw1) ? raw1 : 0.0;
                    const double v = 0.5 * (v0 + v1);
                    acc += v * v;
                }
            } else {
                for (i = 0; i < nSamples; ++i) {
                    const double raw = (double)in[0][i];
                    const double v = isfinite(raw) ? raw : 0.0;
                    acc += v * v;
                }
            }
            blockRms = sqrt(acc / (double)nSamples);
            if (blockRms > 1.0e-5 && !(s->rmsIn > 1.0e-5))
                s->rmsIn = blockRms;
            else
                s->rmsIn += (blockRms - s->rmsIn) * cIn;
        } else {
            s->rmsIn += (0.0 - s->rmsIn) * cIn;
        }
        if (blockRms > s->rmsInBurst)
            s->rmsInBurst = blockRms;
        else
            s->rmsInBurst += (blockRms - s->rmsInBurst) * cPk;
        if (blockRms > s->rmsInPeak)
            s->rmsInPeak = blockRms;
        s->blockRmsCur = blockRms;
        pl_lpc_i_onset_track_block(blockRms, s->rmsIn, nSamples, s->sampleRate,
                              s->winLen, s->updSamples,
                              &s->kOnsetBoostLeft, &s->rmsPrevBlock,
                              &s->wasQuiet, &s->wasDeepSilence,
                              &s->snapNextEst, &s->onsetAge);
    }

    /* Schaetzung VOR dem Schreiben des aktuellen Frames - exakt die Reihenfolge
     * der frueheren Pro-Stimme-Analyse, damit die Koeffizienten und damit das
     * Hoerbild bit-gleich bleiben. */
    if (s->updLeft <= 0) {
        int active = 0;
        const int paused = pl_lpc_i_is_paused(s->blockRmsCur, s->rmsIn,
                                         s->rmsInPeak, s->kValid);
        if (!paused) {
            /* C4: genau eine Schaetzung je Update (Mono-Summe bei Stereo). */
            if (lpc_shared_autocorrelation(s, 0)) {
                double aNew[PL_LPC_ORDER + 1];
                double kNew[PL_LPC_ORDER + 1];
                if (pl_lpc_i_levinson(s->acf, aNew, s->order, kNew)) {
                    double aSm[PL_LPC_ORDER + 1];
                    memset(aSm, 0, sizeof(aSm));
                    if (s->cepstrumEnabled && s->ceps != NULL) {
                        pl_lpc_i_smooth_reflection_ceps(
                            s->kCur, &s->kValid, kNew, s->order,
                            s->updSamples, s->sampleRate, s->ceps,
                            s->lookaheadEnabled);
                    } else {
                        pl_lpc_i_smooth_reflection(
                            s->kCur, &s->kValid, kNew,
                            s->order, s->updSamples, s->sampleRate,
                            &s->kOnsetBoostLeft,
                            &s->snapNextEst, s->onsetAge);
                    }
                    /* UNGEDAEMPFT speichern; die Bandwidth Expansion und die
                     * Praegestaerke wendet jede Stimme beim Abgreifen an. */
                    pl_lpc_i_from_reflection(s->kCur, aSm, s->order);
                    memcpy(s->aCur, aSm,
                           sizeof(double) * (PL_LPC_ORDER + 1));
                    active = 1;
                }
            }
        } else {
            /* Pausen-Freeze: kCur/aCur bleiben unveraendert; der Zeitstempel
             * laeuft trotzdem weiter (der Ring bleibt zusammenhaengend). */
            active = s->lastActive;
        }
        if (s->kOnsetBoostLeft > 0) {
            s->kOnsetBoostLeft = (s->kOnsetBoostLeft > s->updSamples)
                ? (s->kOnsetBoostLeft - s->updSamples) : 0;
        }
        s->lastActive = active;
        s->updLeft = s->updSamples;
        lpc_shared_store(s, s->aCur);
    }

    /* Eingang pre-emphasiert in den gemeinsamen Ring schreiben. */
    for (i = 0; i < nSamples; ++i) {
        for (ch = 0; ch < s->nChannels; ++ch) {
            const float* src = (in != NULL)
                ? ((ch < nChannels && in[ch] != NULL) ? in[ch] : in[0])
                : NULL;
            double raw = (src != NULL) ? (double)src[i] : 0.0;
            if (!isfinite(raw))
                raw = 0.0;
            const double x = raw - s->preAlpha * s->preState[ch];
            s->preState[ch] = raw;
            s->win[ch][s->winPos] = (float)(isfinite(x) ? x : 0.0);
        }
        s->winPos = (s->winPos + 1) % s->winLen;
        if (s->winFill < s->winLen)
            s->winFill++;
    }

    s->tAbs += nSamples;
    s->updLeft -= nSamples;
    if (s->updLeft < 0)
        s->updLeft = 0;
}

/* ======================================================================== */


void pl_lpc_shared_set_cepstrum_enabled(PL_LpcShared* s, int enabled)
{
    if (s == NULL)
        return;
    s->cepstrumEnabled = (enabled != 0) ? 1 : 0;
}

int pl_lpc_shared_get_cepstrum_enabled(const PL_LpcShared* s)
{
    return (s != NULL) ? s->cepstrumEnabled : 0;
}


void pl_lpc_shared_set_lookahead_enabled(PL_LpcShared* s, int enabled)
{
    if (s == NULL)
        return;
    s->lookaheadEnabled = (enabled != 0) ? 1 : 0;
}

int pl_lpc_shared_get_lookahead_enabled(const PL_LpcShared* s)
{
    return (s != NULL) ? s->lookaheadEnabled : 0;
}

void pl_lpc_shared_set_allow_low_shelf(PL_LpcShared* s, int allow)
{
    if (s == NULL)
        return;
    s->allowLowShelf = (allow != 0) ? 1 : 0;
}

void pl_lpc_shared_set_source_f0(PL_LpcShared* s, double f0Hz, int voiced)
{
    if (s == NULL)
        return;
    s->extF0Hz    = (isfinite(f0Hz) && f0Hz > 0.0) ? f0Hz : 0.0;
    s->extVoiced  = (voiced != 0) ? 1 : 0;
    s->extF0Valid = 1;
}


int pl_lpc_shared_debug_k(const PL_LpcShared* s, double* k, int maxOrder)
{
    int n, i;
    if (s == NULL || k == NULL || maxOrder <= 0)
        return 0;
    if (!s->kValid)
        return 0;
    n = (maxOrder < s->order) ? maxOrder : s->order;
    if (n <= 0)
        return 0;
    for (i = 1; i <= n; ++i)
        k[i - 1] = s->kCur[i];
    return n;
}

/* ---- 1./2. Analyse und inverse Filterung ------------------------------- */
