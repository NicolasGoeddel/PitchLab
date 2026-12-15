/*
 * Copyright 2019 Leo McCormack
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR
 * OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

/**
 * @file sparta_pitch_shift.c
 * @brief Plugin-lokale FFT-Phasen-Vocoder Pitch-Shift-Engine
 *
 * Plugin-lokale Kopie von `saf_utility_pitch.c` (Bernsee/SMB) mit folgenden
 * Haertungen (Phasenakkumulation, kein Reset, Bin-Mapping, COLA, Smoothing):
 *  - RC-1: Phasenakkumulation in `double` mit Wrap nach [-pi, pi)
 *  - RC-2: kein Zustands-Reset bei Faktor-Aenderungen (Reset-Block entfernt)
 *  - RC-4: fraktionales, energienormiertes Bin-Mapping
 *  - RC-5: COLA-Normalisierung aus sum(w^2) statt festem 2/osamp
 *  - Smoothing im log2-Bereich, pro Analyse-Frame
 *
 * Adapted from: http://blogs.zynaptiq.com/bernsee/pitch-shifting-using-the-ft/
 * Original Copyright notice:
 * COPYRIGHT 1999-2015 Stephan M. Bernsee <s.bernsee [AT] zynaptiq [DOT] com>
 *
 *                         The Wide Open License (WOL)
 *
 * Permission to use, copy, modify, distribute and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice and this license appear in all source copies.
 * THIS SOFTWARE IS PROVIDED "AS IS" WITHOUT EXPRESS OR IMPLIED WARRANTY OF
 * ANY KIND. See http://www.dspguru.com/wol.htm for more information.
 */

#include "sparta_pitch_shift.h"

/* WP-60: Formant-Stufe (Spektralhuellkurve per Cepstrum). Reines C11,
 * allokiert ausschliesslich in create()/prepare(), im Audio-Pfad nur Rechnung. */
#include "pl_formant.h"

/* WP-88a: portables SIMD-Mathe-Modul (atan2f/sincosf), Laufzeit-Dispatch. */
#include "pl_simd_math.h"

/* WP-113: Voice Character im Phase Vocoder (Phase-0 kalibriert gegen WSOLA
 * WP-110). 0.42 = Luftband-Anteil relativ zur Frame-Energie. */
#define PL_SPARTA_VC_K_AIR ( 0.42f )

/* WP-32b: Die Glaettungs-Zeitkonstante wird vom Control-Thread nur noch als
 * ATOMARER Wunsch hinterlegt und vom Audio-Thread am Blockanfang uebernommen
 * (blockgranular). So teilen sich beide Threads kein `double` mehr.
 * `smoothingTauSec` selbst ist danach audio-thread-eigen. */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_SPARTA_ATOMIC_DOUBLE   _Atomic double
# define PL_SPARTA_ATOMIC_INIT(p,v) atomic_init((p), (v))
# define PL_SPARTA_LOAD_D(p)        atomic_load_explicit((p), memory_order_relaxed)
# define PL_SPARTA_STORE_D(p,v)     atomic_store_explicit((p), (v), memory_order_relaxed)
#else
# define PL_SPARTA_ATOMIC_DOUBLE   double
# define PL_SPARTA_ATOMIC_INIT(p,v) (*(p) = (v))
# define PL_SPARTA_LOAD_D(p)        (*(p))
# define PL_SPARTA_STORE_D(p,v)     (*(p) = (v))
#endif

/**
 * Main structure for the (plugin-lokalen) SMB pitch shifter
 */
typedef struct _sparta_pitchShift_data
{
    /* parameters */
    int fftFrameSize, osamp, nCH;
    float sampleRate;
    float pitchShiftFactor;     /* zuletzt tatsaechlich angewandter Faktor */

    /* Glaettung / Mapping */
    double logFactorCur;        /* geglaetteter log2-Faktor (One-Pole) */
    double factorCur;           /* aktueller Frame-Faktor = 2^logFactorCur */
    double factorPrevFrame;     /* Faktor des vorherigen Analyse-Frames */
    double frameFStart;         /* Faktor am Frame-Anfang (Bin 0) */
    double frameFEnd;           /* Faktor am Frame-Ende (Bin N/2) */
    double smoothingTauSec;     /* Zeitkonstante; <= 0: kein Smoothing (Audio-Thread) */
    PL_SPARTA_ATOMIC_DOUBLE smoothingTauPending; /* Wunsch (Control-Thread), am Blockanfang uebernommen */
    int binAxisInterp;          /* 1: Faktor linear ueber die Bin-Achse */
    int phaseLockMode;          /* WP-45 / Paket E: 0=Aus, 1=Phase-Lock, 2=Gebiet */
    int lastPeakCount;          /* Diagnose: Spitzen im letzten Frame (Kanal 0) */
    int lastTransientCount;     /* Paket E.2: Transienten-Resets (Kanal 0) */
    int formantMode;            /* WP-60: 0=Ignore, 1=Preserve, 2=Remove */
    float formantScale;         /* WP-98: multiplikative Formant-Skalierung */
    float formantShift;         /* WP-101: 1.0=bleibt stehen, 0.0=wandert mit */
    float formantMix;           /* WP-101: 1.0=voll, 0.0=neutral (dB-linear)  */
    PL_Formant* formant;        /* WP-60: Huellkurven-Schaetzer (vorallokiert) */

    /* internals */
    void* hFFT;
    float* window;
    float** gInFIFO;
    float** gOutFIFO;
    /* WP-85b: reelle FFT. td ist der reelle Zeitpuffer (N Werte), fd das
       einseitige Spektrum (N/2 + 1 komplexe Werte, wie bei pl_rfft). */
    float** gFFTworksp_td;
    float_complex** gFFTworksp_fd;
    float** gLastPhase;
    double** gSumPhase;         /* double: Phasenakkumulation ohne Drift */
    float** gOutputAccum;
    float** gAnaFreq;
    float** gAnaMagn;
    float** gSynFreq;
    float** gSynMagn;
    double** gSynFreqW;         /* Gewichtssumme fuer energienormierte Frequenz */
    int** gAnaLeader;           /* Gebiets-Spitze je Analyse-Bin (WP-45) */
    /* GEBIET (Modus 2): je ZIEL-Bin der Quell-Bin (-1 = unbelegt) und
       der Ziel-Bin der zugehoerigen Gebiets-Spitze. Beides vorallokiert, im
       Audio-Pfad nur geschrieben. */
    int** gGebietSrc;
    int** gGebietLeadSyn;
    /* Paket E.1: Vorframe-Synthese-Zustand fuer Peak-Tracking ueber Bin-Grenzen */
    double** gPrevSynPhase;
    float** gPrevSynMagn;
    int* gPrevSynValid;
    /* Paket E.2: kausaler Spektralflux-Transienten-Detektor (Roh-Betrag) */
    float** gPrevAnaMagn;
    int* gPrevAnaValid;
    float* gFluxEma;
    float* gRmsEma;
    float* gPrevEnergy;
    int* gTransientCooldown;
    int* gRover;
    int stepSize, inFifoLatency;
    /* WP-85: Startversatz der STFT-Hop-Phase in [0, stepSize - 1]. 0 =
       bisheriges Verhalten (bit-identisch); bleibt ueber reset() erhalten. */
    int hopPhaseOffset;

    float olaScale;             /* 1 / COLA-Summe von w^2 */
    float outputGain;           /* linearer Ausgangstrimm (Default 1.0) */
    float* bandGain;            /* Paket F: vorallokierte Bandmaske (N/2 + 1) */
    int bandMaskEnabled;        /* 0 = Aus (bit-identisch), 1 = aktiv */

    /* WP-88a: gemeinsame Synthese-Arbeitspuffer (N/2 + 1). Der Kanal-Loop
       laeuft sequenziell, daher genuegt ein Satz; vorallokiert, damit der
       Audio-Pfad nie allokiert. */
    float* gWorkPhase;
    float* gWorkMag;

    /* WP-90: Synthese-Huellkurve (N/2 + 1). Traegt die Analyse-Huelle plus
       das Tiefton-Regal (Mechanismus A) und wird im Synthese-Schritt statt
       der rohen Analyse-Huelle wieder angewandt. Vorallokiert in create(),
       damit der Audio-Pfad nie allokiert; der Kanal-Loop laeuft sequenziell,
       daher genuegt ein Satz. */
    float* gFormantSynEnv;

    /* WP-98: vorgemappte Cepstrum-Huelle je Frame (N/2 + 1), vorallokiert. */
    float* gFormantWarpedEnv;

    /* WP-76: early unwindowed time-domain transient tracker in gInFIFO[ch] */
    float* gTdRmsEma;      /* slow 60-ms RMS envelope per channel */
    float* gTdPrevSubRms;  /* previous 256-sample sub-block RMS (slope gate) */
    int*   gTdCooldown;    /* refractory cooldown in samples (~45 ms) */
    int*   gTdTransPos;    /* active transient sample index inside gInFIFO [0..N-1], -1 = none */
    int*   gTdPrimed;      /* 0 until first sub-block primes EMA */

    /* WP-113: Spectral Voice Character (vorallokierte LUTs, Default AUS). */
    float*   gCosBin;        /* cos(2*pi*k / N), Laenge N/2 + 1 */
    float*   gAirBandShape;  /* normiertes Luftband 2,0..6,5 kHz, sum(W^2)=1 */
    double   vcTiltK;        /* tan(pi * 800 / sr) */
    float    vcEffAmount;    /* 0 = bit-identischer Bypass */
    float    vcTiltTargetDb; /* Ziel-Tilt in dB (aus pl_voice_char_tilt_db) */
    float    vcTiltCurDb;    /* 20-ms-geglaetteter Tilt */
    float    vcBreathGain;   /* Ziel-Hauch (aus pl_voice_char_breath_gain) */
    float    vcVoicedEnv;    /* 12-ms/20-ms-Voiced-Gate */
    int      vcVoiced;       /* 1 = voiced, 0 = unvoiced */
    uint32_t vcRng;          /* deterministischer xorshift32 */
    uint32_t vcSeedInit;     /* Start-Seed pro Stimmen-Slot */
    int      vcAirLoBin;     /* erster aktiver Luftband-Bin (W > 1e-4) */
    int      vcAirHiBin;     /* letzter aktiver Luftband-Bin (W > 1e-4) */

} sparta_pitchShift_data;

void sparta_pitchShift_create
(
    void** hSmb,
    int nCH,
    int fftFrameSize,
    int osamp,
    float sampleRate
)
{
    sparta_pitchShift_data* h;
    int i, p, j;
    double olaNorm, sr, sumW2;

    /* Genullte Allocation: kein latenter Muell in den Zustandsgroessen */
    *hSmb = calloc(1, sizeof(sparta_pitchShift_data));
    h = (sparta_pitchShift_data*)(*hSmb);

    h->fftFrameSize = fftFrameSize;
    h->osamp = osamp;
    h->sampleRate = sampleRate;
    h->nCH = nCH;
    h->pitchShiftFactor = 1.0f;

    h->logFactorCur = 0.0;      /* log2(1.0) */
    h->factorCur = 1.0;
    h->factorPrevFrame = 1.0;
    h->frameFStart = 1.0;
    h->frameFEnd = 1.0;
    h->smoothingTauSec = SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC;
    PL_SPARTA_ATOMIC_INIT(&h->smoothingTauPending,
                          SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    h->binAxisInterp = 1;
    h->phaseLockMode = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT;
    h->lastPeakCount = 0;
    h->lastTransientCount = 0;
    h->outputGain = 1.0f;
    h->bandMaskEnabled = 0;
    h->bandGain = (float*)malloc1d((size_t)(fftFrameSize / 2 + 1) * sizeof(float));
    for (p = 0; p <= fftFrameSize / 2; p++)
        h->bandGain[p] = 1.0f;
    /* WP-88a: SIMD-Synthese-Arbeitspuffer (je N/2 + 1 Werte). */
    h->gWorkPhase = (float*)malloc1d((size_t)(fftFrameSize / 2 + 1)
                                     * sizeof(float));
    h->gWorkMag = (float*)malloc1d((size_t)(fftFrameSize / 2 + 1)
                                   * sizeof(float));
    /* WP-113: Spectral Voice Character LUTs (vorallokiert, Default AUS). */
    h->gCosBin = (float*)malloc1d((size_t)(fftFrameSize / 2 + 1)
                                  * sizeof(float));
    h->gAirBandShape = (float*)calloc((size_t)(fftFrameSize / 2 + 1),
                                      sizeof(float));
    sr = (sampleRate > 0.0f && isfinite(sampleRate))
       ? (double)sampleRate : 48000.0;
    h->vcTiltK = tan(SAF_PId * 800.0 / sr);
    for (p = 0; p <= fftFrameSize / 2; p++)
        h->gCosBin[p] = (float)cos(2.0 * SAF_PId * (double)p
                                   / (double)fftFrameSize);
    sumW2 = 0.0;
    for (p = 1; p <= fftFrameSize / 2; p++) {
        const double fHz = (double)p * sr / (double)fftFrameSize;
        const double hp = 1.0 / sqrt(1.0 + pow(2000.0 / fHz, 4.0));
        const double lp = 1.0 / sqrt(1.0
            + (fHz / 6500.0) * (fHz / 6500.0));
        const double shape = hp * lp;
        h->gAirBandShape[p] = (float)shape;
        sumW2 += shape * shape;
    }
    if (sumW2 > 1.0e-30) {
        const double invNorm = 1.0 / sqrt(sumW2);
        for (p = 1; p <= fftFrameSize / 2; p++)
            h->gAirBandShape[p] = (float)(h->gAirBandShape[p] * invNorm);
    }
    h->vcAirLoBin = 0;
    h->vcAirHiBin = -1;
    for (p = 1; p <= fftFrameSize / 2; p++) {
        if (h->gAirBandShape[p] > 1.0e-4f) {
            if (h->vcAirHiBin < 0)
                h->vcAirLoBin = p;
            h->vcAirHiBin = p;
        }
    }
    h->vcSeedInit = 0x9E3779B9u;
    h->vcRng = h->vcSeedInit;
    h->vcEffAmount = 0.0f;
    /* WP-90: Synthese-Huellkurve vorallokieren (Mechanismus A). */
    h->gFormantSynEnv = (float*)calloc((size_t)(fftFrameSize / 2 + 1),
                                       sizeof(float));
    /* WP-98: vorgemappte Huelle (gleiche Laenge), Default neutral. */
    h->gFormantWarpedEnv = (float*)calloc((size_t)(fftFrameSize / 2 + 1),
                                          sizeof(float));
    h->formantScale = 1.0f;
    /* WP-101: Defaults halten den Pfad bit-identisch zum Bestand. */
    h->formantShift = 1.0f;
    h->formantMix   = 1.0f;

    /* WP-60 / Paket E.4: Formant-Stufe vorallokieren und Samplerate setzen */
    h->formantMode = SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    h->formant = pl_formant_create(fftFrameSize, nCH);
    pl_formant_set_sample_rate(h->formant, sampleRate);

    /* internals */
    pl_rfft_create(&(h->hFFT), fftFrameSize);
    h->stepSize = fftFrameSize / h->osamp;
    h->inFifoLatency = fftFrameSize - (h->stepSize);
    h->hopPhaseOffset = 0;   /* WP-85: Default = bisheriges Verhalten */
    h->gRover = (int*)malloc1d(nCH * sizeof(int));
    for (i = 0; i < nCH; i++)
        h->gRover[i] = h->inFifoLatency + h->hopPhaseOffset;
    h->window = (float*)malloc1d(fftFrameSize * sizeof(float));
    for (i = 0; i < fftFrameSize; i++)
        h->window[i] = -0.5f * cosf(2.0f * SAF_PI * (float)i / (float)fftFrameSize) + 0.5f;
    h->gInFIFO = (float**)calloc2d(nCH, fftFrameSize, sizeof(float));
    h->gOutFIFO = (float**)calloc2d(nCH, fftFrameSize, sizeof(float));
    h->gFFTworksp_td = (float**)calloc2d(nCH, fftFrameSize, sizeof(float));
    h->gFFTworksp_fd = (float_complex**)calloc2d(nCH, fftFrameSize / 2 + 1,
                                                 sizeof(float_complex));
    h->gLastPhase = (float**)calloc2d(nCH, fftFrameSize / 2 + 1, sizeof(float));
    /* Phasenakkumulator in double, damit selbst ohne Wrap kein Genauigkeits-
       verlust entstuende (RC-1) */
    h->gSumPhase = (double**)calloc2d(nCH, fftFrameSize / 2 + 1, sizeof(double));
    h->gOutputAccum = (float**)calloc2d(nCH, 2 * fftFrameSize, sizeof(float));
    h->gAnaFreq = (float**)calloc2d(nCH, fftFrameSize, sizeof(float));
    h->gAnaMagn = (float**)calloc2d(nCH, fftFrameSize, sizeof(float));
    /* calloc statt malloc: keine uninitialisierten Synthese-Arrays (RC-6/6.5) */
    h->gSynFreq = (float**)calloc2d(nCH, fftFrameSize, sizeof(float));
    h->gSynMagn = (float**)calloc2d(nCH, fftFrameSize, sizeof(float));
    h->gSynFreqW = (double**)calloc2d(nCH, fftFrameSize, sizeof(double));
    /* Gebiets-Spitze je Analyse-Bin; vorallokiert, kein Alloc im Audio-Pfad */
    h->gAnaLeader = (int**)calloc2d(nCH, fftFrameSize / 2 + 1, sizeof(int));
    /* GEBIET (Modus 2): Belegung der Ziel-Bins und Ziel-Bin der Spitze je
       Ziel-Bin. -1 heisst "kein Quell-Bin". */
    h->gGebietSrc = (int**)calloc2d(nCH, fftFrameSize / 2 + 1, sizeof(int));
    h->gGebietLeadSyn = (int**)calloc2d(nCH, fftFrameSize / 2 + 1, sizeof(int));
    for (i = 0; i < nCH; i++) {
        for (p = 0; p <= fftFrameSize / 2; p++) {
            h->gGebietSrc[i][p] = -1;
            h->gGebietLeadSyn[i][p] = p;
        }
    }
    /* Paket E.1/E.2: vorallokierte Zustandspuffer fuer Peak-Tracking und
       Spektralflux-Transienten-Detektor (null Audio-Thread-Allokationen). */
    h->gPrevSynPhase = (double**)calloc2d(nCH, fftFrameSize / 2 + 1, sizeof(double));
    h->gPrevSynMagn = (float**)calloc2d(nCH, fftFrameSize / 2 + 1, sizeof(float));
    h->gPrevSynValid = (int*)calloc((size_t)nCH, sizeof(int));
    h->gPrevAnaMagn = (float**)calloc2d(nCH, fftFrameSize / 2 + 1, sizeof(float));
    h->gPrevAnaValid = (int*)calloc((size_t)nCH, sizeof(int));
    h->gFluxEma = (float*)calloc((size_t)nCH, sizeof(float));
    h->gRmsEma = (float*)calloc((size_t)nCH, sizeof(float));
    h->gPrevEnergy = (float*)calloc((size_t)nCH, sizeof(float));
    h->gTransientCooldown = (int*)calloc((size_t)nCH, sizeof(int));
    /* WP-76: Zeitbereichs-Transientenverfolgung (pro Kanal, vorallokiert). */
    h->gTdRmsEma = (float*)calloc((size_t)nCH, sizeof(float));
    h->gTdPrevSubRms = (float*)calloc((size_t)nCH, sizeof(float));
    h->gTdCooldown = (int*)calloc((size_t)nCH, sizeof(int));
    h->gTdTransPos = (int*)calloc((size_t)nCH, sizeof(int));
    h->gTdPrimed = (int*)calloc((size_t)nCH, sizeof(int));
    for (i = 0; i < nCH; i++)
        h->gTdTransPos[i] = -1;

    /* COLA-Normierung: Mittelwert von sum_j w^2(p + j*hop) ueber p = 0..hop-1.
       Ersetzt das hart verdrahtete 2/osamp (RC-5, behebt den -2.5 dB Fehler). */
    olaNorm = 0.0;
    for (p = 0; p < h->stepSize; p++) {
        double s = 0.0;
        for (j = 0; j < h->osamp; j++) {
            double w = (double)h->window[p + j * h->stepSize];
            s += w * w;
        }
        olaNorm += s;
    }
    olaNorm /= (double)h->stepSize;
    h->olaScale = (olaNorm > 1e-12) ? (float)(1.0 / olaNorm) : 1.0f;
}

void sparta_pitchShift_destroy
(
    void** const hSmb
)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(*hSmb);
    if (h != NULL) {
        pl_formant_destroy(&(h->formant));
        pl_rfft_destroy(&(h->hFFT));
        free(h->window);
        free(h->gRover);
        free(h->gInFIFO);
        free(h->gOutFIFO);
        free(h->gFFTworksp_td);
        free(h->gFFTworksp_fd);
        free(h->gLastPhase);
        free(h->gSumPhase);
        free(h->gOutputAccum);
        free(h->gAnaFreq);
        free(h->gAnaMagn);
        free(h->gSynFreq);
        free(h->gSynMagn);
        free(h->gSynFreqW);
        free(h->gAnaLeader);
        free(h->gGebietSrc);
        free(h->gGebietLeadSyn);
        free(h->gPrevSynPhase);
        free(h->gPrevSynMagn);
        free(h->gPrevSynValid);
        free(h->gPrevAnaMagn);
        free(h->gPrevAnaValid);
        free(h->gFluxEma);
        free(h->gRmsEma);
        free(h->gPrevEnergy);
        free(h->gTransientCooldown);
        free(h->gTdRmsEma);
        free(h->gTdPrevSubRms);
        free(h->gTdCooldown);
        free(h->gTdTransPos);
        free(h->gTdPrimed);
        free(h->bandGain);
        free(h->gWorkPhase);
        free(h->gFormantSynEnv);
        free(h->gFormantWarpedEnv);
        free(h->gWorkMag);
        free(h->gCosBin);
        free(h->gAirBandShape);
        free(h);
        h = NULL;
        *hSmb = NULL;
    }
}

/* ------------------------------------------------------------------ */
/*            WP-45: Spitzensuche und Gebietsbildung (Analyse)        */
/* ------------------------------------------------------------------ */

/* Wickelt einen Phasenwinkel deterministisch auf [-pi, pi). Gleiche Formel wie
 * im Synthese-Pfad, hier als Helfer fuer die Phase-Lock-Rechnung. */
static double pl_sparta_wrap_phase(double x)
{
    return x - 2.0 * SAF_PId * round(x / (2.0 * SAF_PId));
}

/* Spitzenkriterium: Bin betragsgroesser als alle Bins im Abstand 1..radius
 * links und rechts. Raender werden als fehlende Nachbarn behandelt (kein
 * kuenstlicher Zwangswert), damit auch Bin 0 bzw. N/2 Spitze sein koennen. */
static int pl_sparta_is_peak(const float* m, int k, int n2, int radius, float floor)
{
    float v = m[k];
    int d;

    if (!(v > 0.0f) || v < floor)
        return 0;
    for (d = 1; d <= radius; d++) {
        if (k - d >= 0 && !(v > m[k - d]))
            return 0;
        if (k + d <= n2 && !(v > m[k + d]))
            return 0;
    }
    return 1;
}

/* Fuellt h->gAnaLeader[ch][k] mit der Index-Nummer der Spitze, zu deren Gebiet
 * das Analyse-Bin k gehoert. Nutzt bewusst das ROHE Betragsspektrum
 * (h->gPrevAnaMagn, unmittelbar vor der WP-60-Formant-Begradigung gesichert),
 * damit Formant=Preserve die Spitzensuche nicht mit hochgezogenen Rausch- und
 * Hochton-Bins ueberflutet. */
static void pl_sparta_assign_regions(sparta_pitchShift_data* h, int ch, int n2)
{
    const int radius = SPARTA_PITCH_SHIFT_PEAK_SEARCH_BINS;
    const float* mag = (h->gPrevAnaMagn != NULL && h->gPrevAnaMagn[ch] != NULL)
                     ? h->gPrevAnaMagn[ch] : h->gAnaMagn[ch];
    int* leader = h->gAnaLeader[ch];
    float maxMagn = 0.0f;
    float floor;
    int k, last, next, count;

    for (k = 0; k <= n2; k++) {
        float v = mag[k];
        if (v > maxMagn)
            maxMagn = v;
    }
    floor = maxMagn * SPARTA_PITCH_SHIFT_PEAK_REL_FLOOR;

    /* Durchgang 1: Spitzen erkennen, jeweils linke Spitze mitschreiben. */
    last = -1;
    count = 0;
    for (k = 0; k <= n2; k++) {
        if (pl_sparta_is_peak(mag, k, n2, radius, floor)) {
            last = k;
            count++;
            leader[k] = k;
        } else {
            leader[k] = last;
        }
    }
    if (ch == 0)
        h->lastPeakCount = count;
    if (count == 0)
        return;

    /* Durchgang 2: naeher an der rechten Spitze? Dann umhaengen. */
    next = -1;
    for (k = n2; k >= 0; k--) {
        if (pl_sparta_is_peak(mag, k, n2, radius, floor))
            next = k;
        if (leader[k] < 0) {
            leader[k] = next;
        } else if (next >= 0 && (next - k) < (k - leader[k])) {
            leader[k] = next;   /* Gleichstand: links gewinnt (strikt <) */
        }
    }
}

/* ------------------------------------------------------------------ */
/*     WP-45 GEBIET: Gebiete als Ganzes verschieben (Modus 4)          */
/* ------------------------------------------------------------------ */

/* Faktor an einem Analyse-Bin; Formel und Clamps sind identisch zur
 * bestehenden Mapping-Schleife. Nur gebuendelt, damit die Gebiets-Abbildung
 * denselben Faktorbegriff benutzt wie das Band-fuer-Band-Mapping. Reiner
 * Lesezugriff, keine Allokation. */
static double pl_sparta_bin_factor(const sparta_pitchShift_data* h, int k,
                                   int n2, double fStart, double fEnd)
{
    double fk;

    if (h->binAxisInterp)
        fk = fStart + (fEnd - fStart) * (double)k / (double)n2;
    else
        fk = fEnd;
    if (!isfinite(fk) || fk < SPARTA_PITCH_SHIFT_MIN_FACTOR)
        fk = SPARTA_PITCH_SHIFT_MIN_FACTOR;
    if (fk > SPARTA_PITCH_SHIFT_MAX_FACTOR)
        fk = SPARTA_PITCH_SHIFT_MAX_FACTOR;
    return fk;
}

/* GEBIET (WP-45, Modus 4): verschiebt jedes Gebiet starr um einen festen
 * Bin-Offset, statt jeden Quell-Bin einzeln fraktional auf zwei Ziel-Bins zu
 * verteilen.
 *
 * Warum: Beim fraktionalen Band-fuer-Band-Mapping landen mehrere Quellen in
 * einem Ziel-Bin; dort werden Betraege addiert und Frequenzen betragsgewichtet
 * gemittelt. Daraus entstehen Summen- und Differenzprodukte (Seitenbaender,
 * "Ringmodulator", "wie zwei Toene") und Ausloeschungen. Hier bleibt ein
 * Gebiet in seiner inneren Struktur zusammen, und jedes Ziel-Bin hat
 * hoechstens eine Quelle.
 *
 * Schritt 1 - Offset je Gebiet:
 *   Zielposition der Spitze = round(peak * f_peak) und
 *   offset = Zielposition - peak. ALLE Bins des Gebiets werden mit genau
 *   diesem Offset abgebildet (dest = src + offset). Der Faktor wird also
 *   einmal je Gebiet an der Spitze ausgewertet und nicht pro Bin, damit das
 *   Gebiet nicht auseinandergezogen wird.
 *
 * Schritt 2 - Kollisionsregel (KEIN Addieren):
 *   Landen zwei Quell-Bins im selben Ziel-Bin (bei Faktor < 1 ueberlappen
 *   benachbarte Gebiete), gewinnt der Beitrag mit dem GROESSEREN Betrag; der
 *   kleinere wird verworfen. Das ist die eigentliche Unterdrueckung der
 *   Summen-/Differenzprodukte. Die Belegung merkt sich gGebietSrc[] (-1 =
 *   frei), es wird also nicht ueber den Betrag 0 als Marker getaeuscht.
 *
 * Schritt 3 - Lueckenregel:
 *   Bei Faktor > 1 waechst der Abstand zwischen zwei abgebildeten Gebieten;
 *   die Bins dazwischen bleiben ohne Quelle und wuerden als Loch ein "duennes"
 *   Klangbild ergeben. Jedes solche Bin wird aus dem NAECHSTGELEGENEN
 *   belegten Bin gefuellt und uebernimmt dessen Betrag, Frequenz und
 *   Gebiets-Spitze (Betrag/Frequenz werden also gehalten, nicht hochgerechnet).
 *
 * Ziel-Frequenz: die Frequenz des Quell-Bins, skaliert mit dem Faktor des
 * Gebiets. Eine betragsgewichtete Mittelung ueber mehrere Quellen entfaellt,
 * weil es keine Mehrfachbelegung mehr gibt.
 *
 * Puffer: gGebietSrc[ch][dest] (Quell-Bin, -1 = unbelegt) und
 * gGebietLeadSyn[ch][dest] (Ziel-Bin der Gebiets-Spitze). Beide in create()
 * vorallokiert, in destroy() freigegeben. Diese Funktion schreibt nur.
 * Deterministisch, keine Allokation, keine Sperre, kein Log.
 */
static void pl_sparta_map_regions(sparta_pitchShift_data* h, int ch, int n2,
                                  double fStart, double fEnd)
{
    int* srcOf = h->gGebietSrc[ch];
    int* leadOf = h->gGebietLeadSyn[ch];
    const int* leader = h->gAnaLeader[ch];
    const float* magn = h->gAnaMagn[ch];
    const float* rawMagn = (h->gPrevAnaMagn != NULL && h->gPrevAnaMagn[ch] != NULL)
                         ? h->gPrevAnaMagn[ch] : h->gAnaMagn[ch];
    const float* freq = h->gAnaFreq[ch];
    int k, dest;

    for (dest = 0; dest <= n2; dest++) {
        srcOf[dest] = -1;
        leadOf[dest] = dest;
    }

    /* Schritt 1 + 2: Gebiete sind zusammenhaengende Bereiche mit gleicher
     * Spitze (siehe pl_sparta_assign_regions), ein Vorwaertslauf genuegt. */
    k = 0;
    while (k <= n2) {
        int peak = leader[k];
        int lo, hi, offset, leadSyn, src;
        double fPeak;

        if (peak < 0) {
            k++;
            continue;
        }
        lo = k;
        while (k + 1 <= n2 && leader[k + 1] == peak)
            k++;
        hi = k;
        k++;

        fPeak = pl_sparta_bin_factor(h, peak, n2, fStart, fEnd);
        offset = (int)round((double)peak * fPeak) - peak;
        leadSyn = peak + offset;
        if (leadSyn < 0)
            leadSyn = 0;
        if (leadSyn > n2)
            leadSyn = n2;

        for (src = lo; src <= hi; src++) {
            dest = src + offset;
            if (dest < 0)
                dest = 0;
            if (dest > n2)
                continue;
            /* Kollisionsregel: groesserer Rohbetrag gewinnt, kein Addieren. */
            if (srcOf[dest] >= 0 && !(rawMagn[src] > rawMagn[srcOf[dest]]))
                continue;
            srcOf[dest] = src;
            leadOf[dest] = leadSyn;
            h->gSynMagn[ch][dest] = magn[src];
            h->gSynFreq[ch][dest] = freq[src] * (float)fPeak;
        }
    }

    /* Schritt 3: Lueckenregel. Alle Loecher ZWISCHEN zwei belegten Ziel-Bins
     * werden aus dem naeheren Nachbarn gefuellt; vor dem ersten und nach dem
     * letzten belegten Bin bleibt es bei "keine Quelle" (dort liegt auch im
     * Eingang nichts). */
    {
        int prev = -1;

        for (dest = 0; dest <= n2; dest++) {
            int next, donor;

            if (srcOf[dest] >= 0) {
                prev = dest;
                continue;
            }
            if (prev < 0)
                continue;
            next = dest + 1;
            while (next <= n2 && srcOf[next] < 0)
                next++;
            if (next > n2)
                break;

            donor = ((dest - prev) <= (next - dest)) ? prev : next;
            srcOf[dest] = srcOf[donor];
            leadOf[dest] = leadOf[donor];
            h->gSynMagn[ch][dest] = h->gSynMagn[ch][donor];
            h->gSynFreq[ch][dest] = h->gSynFreq[ch][donor];
        }
    }
}

/* ------------------------------------------------------------------ */
/*  Paket E.1/E.2: Peak-Matching & kausaler Transienten-Detektor      */
/* ------------------------------------------------------------------ */

/* Sucht im Vorframe-Synthesespektrum den passenden Peak zu (peakA, leaderSyn)
 * in einem O(1)-Fenster um kPrevEst und leaderSyn. Liefert -1 bei neu
 * auftauchendem Teilton. */
static int pl_sparta_match_prev_peak(const sparta_pitchShift_data* h, int ch,
                                     int n2, int peakA, int leaderSyn)
{
    const float* prevMagn = h->gPrevSynMagn[ch];
    const float minMagn = 0.15f * h->gSynMagn[ch][leaderSyn];
    int kPrevEst, lo, hi, m;
    int bestPeak = -1, bestPeakDist = 999999;
    float bestPeakMag = 0.0f;
    int bestBin = -1, bestBinDist = 999999;
    float bestBinMag = 0.0f;
    float floorM;

    if (!h->gPrevSynValid[ch])
        return -1;

    floorM = (minMagn > 1e-12f) ? minMagn : 1e-12f;
    kPrevEst = (int)round((double)peakA * h->factorPrevFrame);
    if (kPrevEst < 0)
        kPrevEst = 0;
    if (kPrevEst > n2)
        kPrevEst = n2;

    lo = (leaderSyn < kPrevEst ? leaderSyn : kPrevEst) - 3;
    hi = (leaderSyn > kPrevEst ? leaderSyn : kPrevEst) + 3;
    if (lo < leaderSyn - 8)
        lo = leaderSyn - 8;
    if (hi > leaderSyn + 8)
        hi = leaderSyn + 8;
    if (lo < 0)
        lo = 0;
    if (hi > n2)
        hi = n2;

    for (m = lo; m <= hi; m++) {
        float pm = prevMagn[m];
        int dist, isLocalPeak;

        if (!(pm >= floorM))
            continue;
        dist = m - kPrevEst;
        if (dist < 0)
            dist = -dist;
        isLocalPeak = ((m == 0 || pm >= prevMagn[m - 1])
                       && (m == n2 || pm >= prevMagn[m + 1]));
        if (isLocalPeak) {
            if (bestPeak < 0 || dist < bestPeakDist
                || (dist == bestPeakDist && pm > bestPeakMag)) {
                bestPeak = m;
                bestPeakDist = dist;
                bestPeakMag = pm;
            }
        }
        if (bestBin < 0 || dist < bestBinDist
            || (dist == bestBinDist && pm > bestBinMag)) {
            bestBin = m;
            bestBinDist = dist;
            bestBinMag = pm;
        }
    }
    return (bestPeak >= 0) ? bestPeak : bestBin;
}

/* Kausaler Spektralflux-Transienten-Detektor auf dem ROHEN Analyse-Betrag
 * (vor Formant-Begradigung). Liefert 1 bei scharfem Einsatz (nach ~45 ms
 * Refractory-Cooldown), 0 bei stationaerem/Vibrato-Material. */
static int pl_sparta_detect_transient(sparta_pitchShift_data* h, int ch, int n2)
{
    const float* mag = h->gAnaMagn[ch];
    float* prevMag = h->gPrevAnaMagn[ch];
    double curE = 0.0, sumMag = 0.0, flux = 0.0;
    double hopSec = (h->sampleRate > 0.0f)
                  ? ((double)h->stepSize / (double)h->sampleRate) : 0.01;
    float alpha;
    float curRms, rmsNorm, fluxFloor, normFlux, ratio, eRatio, rmsRatio;
    int cooldownHops, k, triggered = 0;

    if (hopSec <= 0.0)
        hopSec = 0.01;
    alpha = 1.0f - expf((float)(-hopSec / 0.100));
    cooldownHops = (int)llround(0.045 / hopSec);
    if (cooldownHops < 2)
        cooldownHops = 2;

    for (k = 0; k <= n2; k++) {
        float m = mag[k];

        if (!isfinite(m) || m < 0.0f)
            m = 0.0f;
        curE += (double)m * (double)m;
        sumMag += (double)m;
        if (h->gPrevAnaValid[ch] >= 1) {
            float d = m - prevMag[k];

            if (d > 0.0f) {
                float wk = 0.5f + 0.5f * ((float)k / (float)(n2 > 0 ? n2 : 1));
                flux += (double)(wk * d);
            }
        }
        prevMag[k] = m;
    }
    if (!isfinite(curE))
        curE = 0.0;
    if (!isfinite(flux))
        flux = 0.0;
    curRms = sqrtf((float)curE);
    rmsNorm = curRms / (float)h->fftFrameSize;

    if (h->gPrevAnaValid[ch] == 0) {
        h->gRmsEma[ch] = curRms;
        h->gPrevEnergy[ch] = (float)curE;
        h->gPrevAnaValid[ch] = 1;
        return 0;
    }
    if (h->gPrevAnaValid[ch] == 1) {
        h->gFluxEma[ch] = (float)flux;
        h->gRmsEma[ch] += alpha * (curRms - h->gRmsEma[ch]);
        h->gPrevEnergy[ch] = (float)curE;
        h->gPrevAnaValid[ch] = 2;
        return 0;
    }

    if (h->gTransientCooldown[ch] > 0)
        h->gTransientCooldown[ch]--;

    fluxFloor = 1.0e-3f * (float)h->fftFrameSize;
    normFlux = (float)(flux / (sumMag + 1.0e-9));
    ratio = (float)flux / (h->gFluxEma[ch] + fluxFloor);
    eRatio = (float)curE / (h->gPrevEnergy[ch] + 1.0e-12f);
    rmsRatio = curRms / (h->gRmsEma[ch] + fluxFloor);

    if (h->gPrevSynValid[ch] != 0
        && h->gTransientCooldown[ch] == 0
        && curE > 1.0e-8
        && rmsNorm > 0.005f
        && ratio > 3.2f
        && eRatio > 2.0f
        && rmsRatio > 1.5f
        && normFlux > 0.28f) {
        triggered = 1;
        h->gTransientCooldown[ch] = cooldownHops;
    }

    h->gFluxEma[ch] += alpha * ((float)flux - h->gFluxEma[ch]);
    h->gRmsEma[ch] += alpha * (curRms - h->gRmsEma[ch]);
    h->gPrevEnergy[ch] = (float)curE;
    if (!isfinite(h->gFluxEma[ch]))
        h->gFluxEma[ch] = 0.0f;
    if (!isfinite(h->gRmsEma[ch]))
        h->gRmsEma[ch] = 0.0f;
    if (!isfinite(h->gPrevEnergy[ch]))
        h->gPrevEnergy[ch] = 0.0f;

    return triggered;
}

/* WP-76: Kausale Zeitbereichs-Transientenverfolgung im ungefensterten
 * gInFIFO[ch]. Scannt nur den neu angekommenen Hop in 256-Sample-Blöcken,
 * findet den exakten Sample-Peak und haelt die Position ueber Ein-, Mittel-
 * und Ausgangshop phasenkohaerent. Zaehlt Transienten-Ereignisse zentral
 * (inkl. Spektralflux-Fallback), damit beide Detektoren denselben Attack
 * nicht doppelt zaehlen. Rueckgabe: 1 wenn ein aktiver Transient im
 * aktuellen Fenster liegt. Reines C11, keine Allokation, keine Sperre. */
static int pl_sparta_track_td_transient(sparta_pitchShift_data* h, int ch,
                                        int specFluxTriggered)
{
    const int N = h->fftFrameSize;
    const int step = h->stepSize;
    const int startNew = N - step;
    /* 256-Sample-Blöcke: überbrücken mindestens eine Periode typischer
       Stimmen (>=110 Hz), damit die RMS eines sanften Fade-Ins nicht durch
       die Wellenformphase um >1,8x zwischen Blöcken schwankt. Der Peak-
       Index bleibt samplegenau im enthaltenen Block. */
    const int sub = 256;
    const float sr = (h->sampleRate > 1.0f) ? h->sampleRate : 48000.0f;
    const float coef = 1.0f - expf(-(float)sub / (0.060f * sr));
    int cdSamples = (int)(0.045f * sr);
    int p;
    int tdNewEvent = 0;
    int fluxNewEvent = 0;

    if (cdSamples < step)
        cdSamples = step;

    /* Position des laufenden Transienten mit dem FIFO-Shift mitfuehren. */
    if (h->gTdTransPos[ch] >= 0)
        h->gTdTransPos[ch] -= step;
    if (h->gTdTransPos[ch] < 0)
        h->gTdTransPos[ch] = -1;

    for (p = startNew; p < N; p += sub) {
        int m = (p + sub <= N) ? sub : (N - p);
        double e = 0.0;
        float pk = 0.0f;
        int pkIdx = p;
        int q;
        float rms;

        for (q = p; q < p + m; ++q) {
            float x = h->gInFIFO[ch][q];
            if (!isfinite(x))
                x = 0.0f;
            e += (double)x * (double)x;
            if (fabsf(x) > pk) {
                pk = fabsf(x);
                pkIdx = q;
            }
        }
        rms = sqrtf((float)(e / (double)m));
        if (!isfinite(rms))
            rms = 0.0f;

        /* Warmup: ersten Block nur als Referenz setzen (kein Fehltrigger). */
        if (!h->gTdPrimed[ch]) {
            h->gTdRmsEma[ch] = rms;
            h->gTdPrevSubRms[ch] = rms;
            h->gTdPrimed[ch] = 1;
            continue;
        }

        if (h->gTdCooldown[ch] > 0)
            h->gTdCooldown[ch] -= m;

        if (h->gPrevSynValid[ch] != 0
            && h->gTdCooldown[ch] <= 0
            && rms > 0.008f
            && rms > 3.5f * (h->gTdRmsEma[ch] + 0.004f)
            && rms > 1.8f * (h->gTdPrevSubRms[ch] + 0.003f)) {
            h->gTdTransPos[ch] = pkIdx;
            h->gTdCooldown[ch] = cdSamples;
            tdNewEvent = 1;
        }

        h->gTdPrevSubRms[ch] = rms;
        h->gTdRmsEma[ch] += coef * (rms - h->gTdRmsEma[ch]);
        if (!isfinite(h->gTdRmsEma[ch]))
            h->gTdRmsEma[ch] = 0.0f;
    }

    /* Rueckfall auf den Spektralflux, wenn der Zeitbereichs-Slope-Gate den
     * Einsatz nicht sieht (z. B. HF-Transient in lautem Tiefton-Drone). */
    if (specFluxTriggered != 0 && h->gTdTransPos[ch] < 0) {
        float pk = 0.0f;
        int pkIdx = N / 2;
        const int lo = N / 4;
        const int hi = (3 * N) / 4;
        for (p = lo; p < hi; ++p) {
            float x = h->gInFIFO[ch][p];
            float a;
            if (!isfinite(x))
                x = 0.0f;
            a = fabsf(x);
            if (a > pk) {
                pk = a;
                pkIdx = p;
            }
        }
        h->gTdTransPos[ch] = pkIdx;
        fluxNewEvent = 1;
    }

    if (ch == 0 && (tdNewEvent || fluxNewEvent))
        h->lastTransientCount++;

    return (h->gTdTransPos[ch] >= 0
            && h->gTdTransPos[ch] < h->fftFrameSize) ? 1 : 0;
}

/* WP-113: deterministischer xorshift32 in [-1, +1] fuer das Luftband. */
static float pl_sparta_vc_rand(uint32_t* st)
{
    uint32_t x = *st;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (x == 0u)
        x = 0x9E3779B9u;
    *st = x;
    return ((float)(x >> 8) * (1.0f / 8388608.0f)) - 1.0f;
}

void sparta_pitchShift_apply
(
    void* hSmb,
    float pitchShift,
    int frameSize,
    float* indata,
    float* outdata
)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    float magn, phase, tmp;
    float freqPerBin, expct;
    int ch, i, k, fftFrameSize2;
    double fStart, fEnd;
    /* WP-60: geschaetzte Quell-Huellkurve des aktuellen Kanals (nur PRESERVE,
     * sonst NULL). Wird im Synthese-Schritt an der FREQUENZ des jeweiligen
     * Synthese-Bins ausgewertet; siehe Kommentar dort. fenvInv ist der
     * Kehrwert des Huellkurven-Bezugspegels (macht die Begradigung
     * rueckgaengig). */
    const float* fenv;
    float fenvInv;
    /* Energie des Analyse-Frames vor der Formant-Bearbeitung (nur fuer die
     * Pegel-Normalisierung im Synthese-Schritt; 0 = keine Formant-Stufe). */
    double anaEnergy;
    int isTransient;
    /* WP-99e: 1 = gFormantWarpedEnv wurde in diesem Frame bereits gebaut und
     * gilt fuer Analyse-Grenze UND Synthese (keine zweite Warp-Schleife). */
    int warpedReady;

    /* WP-32b: blockgranulare Anwendung der Glaettungs-Zeitkonstante. Der
     * Control-Thread schreibt nur `smoothingTauPending`; hier (Audio-Thread)
     * wird der Wunsch genau einmal pro Block uebernommen. Wirkung <= 1 Block. */
    h->smoothingTauSec = PL_SPARTA_LOAD_D(&h->smoothingTauPending);

    /* set up some handy variables */
    fftFrameSize2 = h->fftFrameSize / 2;
    freqPerBin = h->sampleRate / (float)h->fftFrameSize;
    expct = 2.0f * SAF_PI * (float)(h->stepSize) / (float)h->fftFrameSize;

    /* main processing loop */
    for (ch = 0; ch < h->nCH; ch++) {
        for (i = 0; i < frameSize; i++) {
            /* As long as we have not yet collected enough data just read in */
            h->gInFIFO[ch][h->gRover[ch]] = indata[ch * frameSize + i];
            outdata[ch * frameSize + i] = h->gOutFIFO[ch][h->gRover[ch] - (h->inFifoLatency)];
            h->gRover[ch]++;

            /* now we have enough data for processing */
            if (h->gRover[ch] >= h->fftFrameSize) {
                h->gRover[ch] = h->inFifoLatency; /* zyklisch: waechst nie */

                /* Glaettung genau einmal pro Analyse-Frame fortschreiben (Kanal 0);
                   die uebrigen Kanaele laufen synchron und uebernehmen die Werte. */
                if (ch == 0) {
                    double fTarget = (double)pitchShift;
                    double logTgt;

                    if (!isfinite(fTarget) || fTarget <= 0.0)
                        fTarget = 1.0;
                    if (fTarget < SPARTA_PITCH_SHIFT_MIN_FACTOR)
                        fTarget = SPARTA_PITCH_SHIFT_MIN_FACTOR;
                    if (fTarget > SPARTA_PITCH_SHIFT_MAX_FACTOR)
                        fTarget = SPARTA_PITCH_SHIFT_MAX_FACTOR;
                    logTgt = log2(fTarget);

                    if (h->smoothingTauSec > 0.0) {
                        /* One-Pole im log2-Bereich: coeff = 1 - exp(-hopSec/tau) */
                        double hopSec = (double)h->stepSize / (double)h->sampleRate;
                        double coeff = 1.0 - exp(-hopSec / h->smoothingTauSec);
                        if (coeff < 0.0) coeff = 0.0;
                        if (coeff > 1.0) coeff = 1.0;
                        h->logFactorCur += coeff * (logTgt - h->logFactorCur);
                        /* Snap: verhindert endloses Kleinstgleiten kurz vor dem Ziel */
                        if (fabs(logTgt - h->logFactorCur) < 1e-4)
                            h->logFactorCur = logTgt;
                    }
                    else {
                        /* tau == 0: sofortiges Folgen */
                        h->logFactorCur = logTgt;
                    }

                    h->factorPrevFrame = h->factorCur;
                    h->factorCur = exp2(h->logFactorCur);
                    h->pitchShiftFactor = (float)h->factorCur;
                    /* Faktor-Interpolation ueber die Bin-Achse: Start = vorheriger
                       Frame, Ende = aktueller Frame */
                    h->frameFStart = h->factorPrevFrame;
                    h->frameFEnd = h->factorCur;
                }
                fStart = h->frameFStart;
                fEnd = h->frameFEnd;

                /* WP-101: Formant-Parameter einmal je Hop als Frame-Snapshot
                 * lesen (kein String-Lookup, keine Allokation im Audio-Pfad). */
                const float fMix   = h->formantMix;
                const float fShift = h->formantShift;
                const int   mixNeutral = (fMix <= 1.0e-4f) ? 1 : 0;
                const int   mixScaled  = (!mixNeutral && fMix < 0.9999f) ? 1 : 0;

                for (k = 0; k < h->fftFrameSize; k++)
                    h->gFFTworksp_td[ch][k] = h->gInFIFO[ch][k] * (float)h->window[k];
                pl_rfft_forward(h->hFFT, h->gFFTworksp_td[ch], h->gFFTworksp_fd[ch]);

                /* ***************** ANALYSIS ******************* */
                /* WP-88a: Betrag und Phase als ein SIMD-Batch aus dem
                   komplexen Spektrum. Die Schleife rechnet nur noch
                   Phasendifferenz, Unwrap und True-Frequency; sqrtf/atan2f
                   entfallen hier vollstaendig. */
                pl_simd_cart_to_polar_2x((const float*)h->gFFTworksp_fd[ch],
                                         fftFrameSize2 + 1,
                                         h->gAnaMagn[ch], h->gWorkPhase);
                for (k = 0; k <= fftFrameSize2; k++) {
                    magn = h->gAnaMagn[ch][k];
                    phase = h->gWorkPhase[k];

                    /* NaN/Inf-Waechter: einen kaputten Bin nicht ins OLA tragen,
                       sondern als stille Phase behandeln */
                    if (!isfinite(magn) || !isfinite(phase)) {
                        magn = 0.0f;
                        phase = h->gLastPhase[ch][k];
                    }

                    /* compute phase difference */
                    tmp = phase - h->gLastPhase[ch][k];
                    h->gLastPhase[ch][k] = phase;

                    /* subtract expected phase difference */
                    tmp -= (float)k * expct;

                    /* robuster Unwrap nach [-pi, pi] mit roundf statt
                       Trunkierung (gleichwertig zum qpd-Trick, aber exakt) */
                    tmp -= 2.0f * SAF_PI * roundf(tmp / (2.0f * SAF_PI));
                    if (!isfinite(tmp))
                        tmp = 0.0f;

                    /* get deviation from bin frequency from the +/- Pi interval */
                    tmp = (float)h->osamp * tmp / (2.0f * SAF_PI);

                    /* compute the k-th partials' true frequency */
                    tmp = (float)k * freqPerBin + tmp * freqPerBin;

                    /* store magnitude and true frequency in analysis arrays */
                    h->gAnaMagn[ch][k] = magn;
                    h->gAnaFreq[ch][k] = tmp;
                }

                /* Paket E.2: Transienten-Detektor auf dem ROHEN Betragsspektrum
                 * (vor der Formant-Begradigung). WP-76: dazu die fruehe
                 * Zeitbereichsverfolgung im ungefensterten gInFIFO. */
                isTransient = 0;
                if (h->phaseLockMode != SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF) {
                    isTransient = pl_sparta_detect_transient(h, ch, fftFrameSize2);
                    isTransient = pl_sparta_track_td_transient(h, ch, isTransient);
                }

                /* ************** WP-60: FORMANT-STUFE *************
                   Einmal je Hop und Kanal die Spektralhuellkurve schaetzen und
                   den Analyse-Betrag begradigen. Das geschieht IN-PLACE in
                   gAnaMagn, damit alle folgenden Stufen (Spitzensuche,
                   Gebietsbildung, Band-Abbildung) einheitlich den begradigten
                   Betrag sehen. Die geschaetzte Huelle selbst bleibt in der
                   Formant-Stufe gespeichert und wird bei PRESERVE im
                   Synthese-Schritt wieder angewandt.
                   Bei IGNORE wird der Block vollstaendig uebersprungen: kein
                   zusaetzlicher FFT, kein zusaetzlicher Rechenschritt. */
                anaEnergy = 0.0;
                warpedReady = 0;
                /* WP-101: Formant Depth == 0 % ist exakt neutral (wie IGNORE):
                 * keine Begradigung, keine Wiederanwendung, keine
                 * Energie-Normierung, kein logf/expf. */
                if (!mixNeutral
                    && h->formantMode != SPARTA_PITCH_SHIFT_FORMANT_IGNORE
                    && h->formant != NULL) {
                    const float* env = NULL;
                    const float* envPeak = NULL;
                    /* Bezugspegel der Huelle: die Begradigung ergibt sonst
                     * einen einheitenlosen Betrag und waere um den Faktor der
                     * Huelle zu leise (bei `remove` rund -40 dB). Mit diesem
                     * Faktor bleibt der Pegel; `preserve` macht ihn bei der
                     * Wiederanwendung exakt rueckgaengig (Huelle / Bezug). */
                    const float ref = pl_formant_envelope_scale(h->formant, ch);

                    pl_formant_estimate(h->formant, ch, h->gAnaMagn[ch]);
                    env = pl_formant_envelope(h->formant, ch);
                    envPeak = pl_formant_peak_envelope(h->formant, ch);
                    if (env != NULL) {
                        /* Energie VOR der Begradigung merken. Sie dient im
                         * Synthese-Schritt als Pegel-Referenz: Begradigen +
                         * Wiederanwenden veraendert sonst den Pegel (bei
                         * starkem Downshift um mehrere dB), weil in tiefen
                         * Baendern bis zu
                         * SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST angehoben
                         * wird. */
                        for (k = 0; k <= fftFrameSize2; k++)
                            anaEnergy += (double)h->gAnaMagn[ch][k]
                                       * (double)h->gAnaMagn[ch][k];

                        /* WP-90 Mechanismus A: Synthese-Huellkurve aus der
                         * Analyse-Huelle aufbauen. Analyse-Begradigung nutzt
                         * weiter `env`; nur die Wiederanwendung (PRESERVE)
                         * nutzt `gFormantSynEnv`. */
                        if (h->gFormantSynEnv != NULL) {
                            for (k = 0; k <= fftFrameSize2; k++)
                                h->gFormantSynEnv[k] = env[k];

                            /* Tiefton-Regal NUR beim Nach-unten-Pitchen:
                             * Unterhalb des tiefsten echten Eingangsteiltons
                             * besitzt der Analyseframe keine Information; die
                             * Huelle faellt dort steil ab und wirkt bei der
                             * Wiederanwendung wie ein Hochpass. Das Regal
                             * fuellt diesen Bereich bis hoechstens -14 dB unter
                             * die Formantspitze auf. */
                            if (SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(h->formantMode)
                                && fEnd < 1.0 && ref > PL_FORMANT_ENV_MIN) {
                                int bFirst = -1;
                                double lg = log2(fEnd);
                                float downAmt;
                                float shelf;

                                /* Tiefsten echten Teilton-Peak suchen, BEVOR
                                 * gAnaMagn begradigt wird. */
                                for (k = 4; k < fftFrameSize2; k++) {
                                    const float mk = h->gAnaMagn[ch][k];

                                    if (mk >= ref * 0.015f
                                        && mk >= h->gAnaMagn[ch][k - 1]
                                        && mk >= h->gAnaMagn[ch][k + 1]) {
                                        bFirst = k;
                                        break;
                                    }
                                }

                                downAmt = (float)(fabs(lg) / 0.25);
                                if (downAmt > 1.0f)
                                    downAmt = 1.0f;
                                if (downAmt < 0.0f)
                                    downAmt = 0.0f;
                                /* WP-101: Formant Shift 0 % laesst die Huelle
                                 * mit der Tonhoehe wandern -> kein kuenstliches
                                 * Tiefton-Regal. Bei 100 % exakt unveraendert. */
                                downAmt *= fShift;
                                shelf = 0.0f;
                                if (bFirst >= 0) {
                                    shelf = env[bFirst];
                                    if (shelf > ref
                                        * SPARTA_PITCH_SHIFT_FORMANT_SHELF_CAP_REL)
                                        shelf = ref
                                              * SPARTA_PITCH_SHIFT_FORMANT_SHELF_CAP_REL;
                                }

                                if (bFirst > 0) {
                                    for (k = 1; k < bFirst; k++) {
                                        const float fHz = (float)k * freqPerBin;
                                        float roll = 1.0f;
                                        float tgt;

                                        /* sanfter Abfall unter 80 Hz gegen
                                         * aufdringliches Dröhnen */
                                        if (fHz < 80.0f)
                                            roll = fHz / 80.0f;
                                        tgt = shelf * roll;
                                        if (h->gFormantSynEnv[k] < tgt) {
                                            h->gFormantSynEnv[k] = env[k]
                                                + (tgt - env[k]) * downAmt;
                                        }
                                    }
                                }
                            }

                            /* WP-101: Formant Depth skaliert die
                             * Synthese-Huelle linear in dB um den Bezug `ref`.
                             * 100 % (mixScaled == 0) laesst sie bit-identisch. */
                            if (mixScaled && ref > PL_FORMANT_ENV_MIN) {
                                const float invRef = 1.0f / ref;
                                int kr;

                                for (kr = 0; kr <= fftFrameSize2; kr++) {
                                    float r = h->gFormantSynEnv[kr] * invRef;
                                    if (!(r > 1.0e-8f))
                                        r = 1.0e-8f;
                                    h->gFormantSynEnv[kr] =
                                        ref * expf(fMix * logf(r));
                                }
                            }
                        }

                        /* WP-99e: gewarpte Huellkurve EINMAL pro Frame bauen -
                         * VOR der Begradigungs-Schleife. Sie dient danach zwei
                         * Stellen: der gMax-Grenze im Analyse-Gewinn (sonst
                         * wurde gegen die UNgewarpte Ziel-Huelle begrenzt und
                         * breite Warps liefen ins Leere) und der Synthese.
                         * Quelle ist dieselbe wie in der Synthese:
                         * gFormantSynEnv (falls vorhanden), sonst env. */
                        {
                            /* WP-101: Formant Shift komponiert multiplikativ
                             * mit formantScale in den Warp-Faktor. Bei
                             * Shift 100 % und Scale 1.0 bleibt effScale == 1.0
                             * und die Kurve wird gar nicht erst gebaut
                             * (bit-identisch zum Bestand). */
                            float effScale = h->formantScale;
                            const float* src;
                            int kk;

                            if (SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(h->formantMode)
                                && fShift < 0.9999f) {
                                const double fr = (isfinite(fEnd) && fEnd > 0.0)
                                    ? fEnd : 1.0;
                                effScale = (float)(pow(fr, 1.0 - (double)fShift)
                                                   * (double)h->formantScale);
                            }
                            if (!isfinite(effScale) || effScale < 0.25f)
                                effScale = 0.25f;
                            if (effScale > 4.0f)
                                effScale = 4.0f;

                            src = (h->gFormantSynEnv != NULL)
                                ? (const float*)h->gFormantSynEnv : env;
                            if (h->gFormantWarpedEnv != NULL
                                && fabsf(effScale - 1.0f) > 1.0e-4f) {
                                const float invScale = 1.0f / effScale;

                                for (kk = 0; kk <= fftFrameSize2; kk++) {
                                    const float pos = (float)kk * invScale;
                                    if (pos <= 0.0f) {
                                        h->gFormantWarpedEnv[kk] = src[0];
                                    } else if (pos >= (float)fftFrameSize2) {
                                        h->gFormantWarpedEnv[kk] =
                                            src[fftFrameSize2];
                                    } else {
                                        const int b0 = (int)pos;
                                        const float fr = pos - (float)b0;
                                        h->gFormantWarpedEnv[kk] = src[b0]
                                            + (src[b0 + 1] - src[b0]) * fr;
                                    }
                                }
                                warpedReady = 1;
                            }
                        }

                        for (k = 0; k <= fftFrameSize2; k++) {
                            const float m = h->gAnaMagn[ch][k];
                            float e = env[k];
                            float g;
                            float gMax;

                            /* WP-101: Analyse-Begradigung mit derselben
                             * dB-linearen Formant-Depth-Kurve. */
                            if (mixScaled && ref > PL_FORMANT_ENV_MIN) {
                                float r = e / ref;
                                if (!(r > 1.0e-8f))
                                    r = 1.0e-8f;
                                e = ref * expf(fMix * logf(r));
                            }

                            /* Lokale Untergrenze: in den Luecken zwischen
                               den Teiltonen nie weiter als bis
                               PL_FORMANT_DIV_FLOOR_REL an den lokalen
                               Spektralgipfel herunterteilen. Sonst zieht die
                               Division die Luecken hoch (rauer Klang, Pegel+,
                               Teilton-Schaerfe-). An den Spitzen ist die
                               Huelle gleich dem Betrag, dort wirkt die
                               Grenze nicht. */
                            if (envPeak != NULL) {
                                const float ef = envPeak[k]
                                               * PL_FORMANT_DIV_FLOOR_REL;

                                if (ef > e)
                                    e = ef;
                            }

                            /* WP-90 Mechanismus B: pegeltreuer, dimensions-
                             * loser Gewinn g = ref/e. Die Grenze `gMax` wirkt
                             * direkt auf g (frueher auf m/e, womit `ref`
                             * ungewollt mitmultipliziert wurde). */
                            {
                                int kd;

                                /* WP-99e: die Ziel-Huelle am selben
                                 * (interpolierten) Bin-Achsen-Ziel lesen, an
                                 * dem die Synthese den Teilton platziert. Vorher
                                 * wurde mit dem konstanten fEnd indiziert und
                                 * die Formant-Warpung dabei ignoriert. */
                                {
                                    double fkCap = fEnd;
                                    if (h->binAxisInterp)
                                        fkCap = fStart + (fEnd - fStart)
                                                * (double)k
                                                / (double)fftFrameSize2;
                                    kd = (int)((double)k * fkCap + 0.5);
                                }

                                if (kd < 0)
                                    kd = 0;
                                if (kd > fftFrameSize2)
                                    kd = fftFrameSize2;
                                if (h->formantMode
                                    == SPARTA_PITCH_SHIFT_FORMANT_REMOVE) {
                                    gMax = SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST;
                                } else {
                                    /* WP-99e: gewarpte Huelle, wenn aktiv. */
                                    const float* envDest =
                                        (warpedReady
                                         && h->gFormantWarpedEnv != NULL)
                                            ? (const float*)h->gFormantWarpedEnv
                                            : ((h->gFormantSynEnv != NULL)
                                                ? (const float*)h->gFormantSynEnv
                                                : env);
                                    const float eDest = envDest[kd];
                                    if (eDest > ref * 0.03f) {
                                        gMax = SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST;
                                    } else {
                                        /* WP-99b: QUIET_BOOST (+12 dB) darf
                                         * den NETTO-Gewinn g * (eDest / ref)
                                         * begrenzen, nicht den Zwischenschritt
                                         * g allein. Sonst verliert der Vocoder
                                         * bei normalen Gesangshoehen
                                         * (eDest/ref = -35..-50 dB) bis zu
                                         * 35 dB Hoehen. */
                                        const float denom = (eDest > ref * 1.0e-5f)
                                            ? eDest : (ref * 1.0e-5f);
                                        gMax = SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST
                                             * (ref / denom);
                                        if (gMax < SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST)
                                            gMax = SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST;
                                        if (gMax > SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST)
                                            gMax = SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST;
                                    }
                                }
                            }
                            g = (e > PL_FORMANT_ENV_MIN) ? (ref / e) : 1.0f;
                            if (g > gMax)
                                g = gMax;

                            if (g > 1.0f) {
                                /* Weicher Rauschboden: reine FFT-Rundungs-
                                 * reste (m << ref) werden nicht verstaerkt. */
                                const float mFloor = ref
                                    * SPARTA_PITCH_SHIFT_FORMANT_NOISE_FLOOR_REL;
                                const float m2 = m * m;
                                const float wNoise = m2
                                    / (m2 + mFloor * mFloor + 1.0e-30f);

                                /* Weiche harmonische Maske: an den Teilton-
                                 * Spitzen volle Anhebung, in den Luecken
                                 * ausgeblendet. Bei Faktor 1.0 exakt 1.0. */
                                const float pk = (envPeak != NULL)
                                               ? envPeak[k] : m;
                                const float prom = (pk > PL_FORMANT_ENV_MIN)
                                                 ? (m / pk) : 0.0f;
                                const float p2 = prom * prom;
                                const float hk2 = SPARTA_PITCH_SHIFT_FORMANT_HARM_KNEE
                                                * SPARTA_PITCH_SHIFT_FORMANT_HARM_KNEE;
                                const float wHarm = p2 / (p2 + hk2 + 1.0e-30f);
                                float shiftAmt = (float)(fabs(log2(fEnd)) / 0.15);
                                float wHarmEff;

                                if (shiftAmt > 1.0f)
                                    shiftAmt = 1.0f;
                                if (shiftAmt < 0.0f)
                                    shiftAmt = 0.0f;
                                wHarmEff = 1.0f - shiftAmt * (1.0f - wHarm);
                                g = 1.0f + (g - 1.0f) * wNoise * wHarmEff;
                            }
                            h->gAnaMagn[ch][k] = m * g;
                        }
                    }
                }

                /* WP-60 PRESERVE: Zeiger auf die geschaetzte Quell-Huellkurve.
                 * Ausgewertet wird sie im Synthese-Schritt an der FREQUENZ des
                 * jeweiligen Synthese-Bins (also an der absoluten Frequenz, an
                 * der der verschobene Teilton landet), NICHT an seiner
                 * Quellposition k/f. Nur so steht die Huellkurve im Ausgang an
                 * derselben Frequenz wie im Eingang - das ist der Formant-
                 * Erhalt. Bei IGNORE/REMOVE bleibt der Zeiger NULL und es wird
                 * nichts multipliziert. */
                fenv = NULL;
                fenvInv = 1.0f;
                if (!mixNeutral
                    && SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(h->formantMode)
                    && h->formant != NULL) {
                    const float ref = pl_formant_envelope_scale(h->formant, ch);
                    const float* envNow = pl_formant_envelope(h->formant, ch);

                    /* WP-90: Synthese nutzt die Regal-Huelle, falls vorhanden
                     * (Mechanismus A); sonst exakt wie bisher die Analyse-
                     * Huelle. Ohne aktuelle Huelle bleibt fenv NULL, damit
                     * kein veralteter Puffer aus dem Vorframe angewandt wird. */
                    fenv = (envNow != NULL && h->gFormantSynEnv != NULL)
                         ? (const float*)h->gFormantSynEnv
                         : envNow;
                    fenvInv = (ref > 0.0f) ? (1.0f / ref) : 1.0f;
                }

                /* WP-98/WP-99e: per-Stimme Formant-Skalierung der Huelle.
                 * Die gewarpte Kurve wurde bereits vor der Analyse-
                 * Begradigung in diesem Frame gebaut (warpedReady) und wird
                 * hier nur uebernommen - kein zweiter Warp-Durchlauf. */
                if (fenv != NULL && warpedReady
                    && h->gFormantWarpedEnv != NULL) {
                    fenv = (const float*)h->gFormantWarpedEnv;
                }

                /* ***************** PROCESSING ******************* */
                /* this does the actual pitch shifting */
                memset(h->gSynMagn[ch], 0, h->fftFrameSize * sizeof(float));
                memset(h->gSynFreq[ch], 0, h->fftFrameSize * sizeof(float));
                memset(h->gSynFreqW[ch], 0, h->fftFrameSize * sizeof(double));
                if (h->phaseLockMode == SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION) {
                    /* GEBIET (Modus 4): Gebiete als Ganzes verschieben. Die
                       Spitzen-/Gebietsbildung ist dieselbe wie fuer das
                       Phase-Locking; sie wird hier ausgewertet, weil die
                       Abbildung die Gebietsgrenzen selbst braucht. */
                    pl_sparta_assign_regions(h, ch, fftFrameSize2);
                    pl_sparta_map_regions(h, ch, fftFrameSize2, fStart, fEnd);
                }
                else {
                    /* Modi 0..3: unveraendertes fraktionales Bin-Mapping */
                    for (k = 0; k <= fftFrameSize2; k++) {
                        double fk, p;
                        int i0, i1;
                        double fr, m0, m1, fq;

                        /* Faktor pro Bin: linear ueber die Bin-Achse interpoliert,
                           damit auch bei langen Hops kein Stufensprung entsteht */
                        if (h->binAxisInterp)
                            fk = fStart + (fEnd - fStart) * (double)k / (double)fftFrameSize2;
                        else
                            fk = fEnd;
                        if (!isfinite(fk) || fk < SPARTA_PITCH_SHIFT_MIN_FACTOR)
                            fk = SPARTA_PITCH_SHIFT_MIN_FACTOR;
                        if (fk > SPARTA_PITCH_SHIFT_MAX_FACTOR)
                            fk = SPARTA_PITCH_SHIFT_MAX_FACTOR;

                        /* fraktionales Mapping statt (int)-Trunkierung (RC-4) */
                        p = (double)k * fk;
                        i0 = (int)floor(p);
                        if (i0 < 0)
                            i0 = 0;
                        if (i0 > fftFrameSize2)
                            continue; /* ausserhalb des darstellbaren Spektrums */
                        fr = p - (double)i0;
                        i1 = (i0 < fftFrameSize2) ? (i0 + 1) : i0;

                        m0 = (double)h->gAnaMagn[ch][k] * (1.0 - fr);
                        m1 = (double)h->gAnaMagn[ch][k] * fr;
                        fq = (double)h->gAnaFreq[ch][k] * fk;

                        h->gSynMagn[ch][i0] += (float)m0;
                        h->gSynFreqW[ch][i0] += m0 * fq;
                        h->gSynMagn[ch][i1] += (float)m1;
                        h->gSynFreqW[ch][i1] += m1 * fq;
                    }
                    /* energienormierte, reihenfolgeunabhaengige Ziel-Frequenz */
                    for (k = 0; k <= fftFrameSize2; k++) {
                        h->gSynFreq[ch][k] = (h->gSynMagn[ch][k] > 1e-12f)
                            ? (float)(h->gSynFreqW[ch][k] / (double)h->gSynMagn[ch][k])
                            : 0.0f;
                    }
                }

                /* ***************** SYNTHESIS ******************* */
                if (h->phaseLockMode == SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF) {
                    /* Bei AUS etwaigen Tracking-/Detektor-Zustand ruecksetzen,
                       damit ein spaeteres Umschalten sauber neu startet. */
                    h->gPrevSynValid[ch] = 0;
                    h->gPrevAnaValid[ch] = 0;
                    h->gTransientCooldown[ch] = 0;
                    h->gTdRmsEma[ch] = 0.0f;
                    h->gTdPrevSubRms[ch] = 0.0f;
                    h->gTdCooldown[ch] = 0;
                    h->gTdTransPos[ch] = -1;
                    h->gTdPrimed[ch] = 0;

                    /* Bisheriger Pfad, unveraendert: jeder Bin fuehrt seine
                       Phase eigenstaendig weiter (bit-identisch bei AUS). */
                    for (k = 0; k <= fftFrameSize2; k++) {
                        double acc;

                        /* get magnitude and true frequency from synthesis arrays */
                        magn = h->gSynMagn[ch][k];

                        /* WP-60 PRESERVE: die urspruengliche Huellkurve an der
                           Frequenz dieses Synthese-Bins wieder anwenden. Die
                           Teiltonen sind bereits verschoben; die Huellkurve
                           steht damit wieder dort, wo sie im Eingang stand.
                           IGNORE und REMOVE betreten diesen Zweig nicht. */
                        if (fenv != NULL)
                            magn *= fenv[k] * fenvInv;

                        tmp = h->gSynFreq[ch][k];

                        /* subtract bin mid frequency */
                        tmp -= (float)k * freqPerBin;

                        /* get bin deviation from freq deviation */
                        tmp /= freqPerBin;

                        /* take osamp into account */
                        tmp = 2.0f * SAF_PI * tmp / (h->osamp);

                        /* add the overlap phase advance back in */
                        tmp += (float)k * expct;

                        /* Akkumulation in double und Wrap nach [-pi, pi):
                           verhindert das unbegrenzte Anwachsen (RC-1) */
                        acc = h->gSumPhase[ch][k] + (double)tmp;
                        acc -= 2.0 * SAF_PId * round(acc / (2.0 * SAF_PId));
                        if (!isfinite(acc))
                            acc = 0.0; /* einmaliger Ausreisser vergiftet den Bin nicht */
                        h->gSumPhase[ch][k] = acc;

                        phase = (float)acc;
                        h->gWorkMag[k] = magn;
                        h->gWorkPhase[k] = phase;
                    }
                }
                else if (isTransient) {
                    /* WP-76: True-Time-Phasenreset. Die Phase wird am exakten
                       Sample-Zeitpunkt des Transienten im Fenster ausgerichtet
                       (nicht mehr 1/f-verzerrt ueber die Quell-Bin-Phase).
                       Bei leisen Analyse-Bins analytische lineare Phase, damit
                       auch Nicht-Oktav-Verschiebungen (+7/-5 HT) kohaerent
                       bleiben. Betraege im FULL-Modus lueckenfrei interpoliert
                       (kein Odd-Bin-Null-Muster / N/2-Spiegelecho). */
                    const float* rawMag =
                        (h->gPrevAnaMagn != NULL && h->gPrevAnaMagn[ch] != NULL)
                        ? h->gPrevAnaMagn[ch] : h->gAnaMagn[ch];
                    float maxRawMag = 0.0f;
                    int transPos = h->gTdTransPos[ch];

                    if (transPos < 0 || transPos >= h->fftFrameSize)
                        transPos = -1;

                    for (k = 0; k <= fftFrameSize2; k++) {
                        if (rawMag[k] > maxRawMag)
                            maxRawMag = rawMag[k];
                    }

                    if (h->phaseLockMode != SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION)
                        pl_sparta_assign_regions(h, ch, fftFrameSize2);

                    for (k = 0; k <= fftFrameSize2; k++) {
                        double resetPhase;

                        if (h->phaseLockMode == SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION) {
                            int src = h->gGebietSrc[ch][k];
                            if (src < 0) {
                                h->gSumPhase[ch][k] = 0.0;
                                h->gWorkMag[k] = 0.0f;
                                h->gWorkPhase[k] = 0.0f;
                                continue;
                            }
                            magn = h->gSynMagn[ch][k];
                        } else {
                            double fk = pl_sparta_bin_factor(h, k, fftFrameSize2,
                                                             fStart, fEnd);
                            double srcPos = (double)k / fk;
                            if (srcPos >= 0.0
                                && srcPos <= (double)fftFrameSize2) {
                                int b0 = (int)floor(srcPos);
                                double fr = srcPos - (double)b0;
                                int b1 = (b0 < fftFrameSize2) ? (b0 + 1) : b0;
                                magn = (float)((double)h->gAnaMagn[ch][b0]
                                               * (1.0 - fr)
                                             + (double)h->gAnaMagn[ch][b1] * fr);
                                if (anaEnergy <= 0.0)
                                    magn /= sqrtf((float)fk);
                            } else {
                                magn = 0.0f;
                            }
                            h->gSynMagn[ch][k] = magn;
                        }

                        if (transPos >= 0
                            && rawMag[k] < 0.015f * maxRawMag) {
                            double linPh = -2.0 * SAF_PId * (double)k
                                         * (double)transPos
                                         / (double)h->fftFrameSize;
                            resetPhase = pl_sparta_wrap_phase(linPh);
                        } else {
                            resetPhase = pl_sparta_wrap_phase(
                                (double)h->gLastPhase[ch][k]);
                        }
                        if (!isfinite(resetPhase))
                            resetPhase = 0.0;
                        h->gSumPhase[ch][k] = resetPhase;

                        if (fenv != NULL)
                            magn *= fenv[k] * fenvInv;

                        phase = (float)resetPhase;
                        h->gWorkMag[k] = magn;
                        h->gWorkPhase[k] = phase;
                    }
                    for (k = 0; k <= fftFrameSize2; k++) {
                        h->gPrevSynPhase[ch][k] = h->gSumPhase[ch][k];
                        h->gPrevSynMagn[ch][k] = h->gSynMagn[ch][k];
                    }
                    h->gPrevSynValid[ch] = 1;
                }
                else {
                    int peakA;

                    /* Paket E.1: Zuerst Rueckfall-Akkumulation aller Bins fuer
                       unbelegte/schwache Baender. */
                    for (k = 0; k <= fftFrameSize2; k++) {
                        double acc;

                        tmp = h->gSynFreq[ch][k];
                        tmp -= (float)k * freqPerBin;
                        tmp /= freqPerBin;
                        tmp = 2.0f * SAF_PI * tmp / (h->osamp);
                        tmp += (float)k * expct;

                        acc = h->gSumPhase[ch][k] + (double)tmp;
                        acc -= 2.0 * SAF_PId * round(acc / (2.0 * SAF_PId));
                        if (!isfinite(acc))
                            acc = 0.0;
                        h->gSumPhase[ch][k] = acc;
                    }

                    /* Spitzen und Gebiete im Analyse-Betragsspektrum bilden.
                       GEBIET hat das schon im Abbildungsschritt erledigt. */
                    if (h->phaseLockMode != SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION)
                        pl_sparta_assign_regions(h, ch, fftFrameSize2);

                    /* E.1: Spitzenphasen mit Peak-Tracking ueber Bin-Grenzen
                       und Fenstermitten-Paritaet ((leaderSyn - kMatch) * pi)
                       fortschreiben. */
                    for (peakA = 0; peakA <= fftFrameSize2; peakA++) {
                        double fPeak, leadPhase;
                        int leaderSyn, kMatch;

                        if (h->gAnaLeader[ch][peakA] != peakA)
                            continue;

                        fPeak = pl_sparta_bin_factor(h, peakA, fftFrameSize2,
                                                     fStart, fEnd);
                        leaderSyn = (int)round((double)peakA * fPeak);
                        if (leaderSyn < 0)
                            leaderSyn = 0;
                        if (leaderSyn > fftFrameSize2)
                            leaderSyn = fftFrameSize2;

                        if (h->phaseLockMode == SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION
                            && h->gGebietSrc[ch][leaderSyn] != peakA)
                            continue;
                        if (!(h->gSynMagn[ch][leaderSyn] > 1e-12f))
                            continue;

                        kMatch = pl_sparta_match_prev_peak(h, ch, fftFrameSize2,
                                                           peakA, leaderSyn);
                        if (kMatch >= 0) {
                            double basePhase = h->gPrevSynPhase[ch][kMatch];
                            double omegaStep = 2.0 * SAF_PId
                                * ((double)h->gSynFreq[ch][leaderSyn]
                                   / (double)h->sampleRate)
                                * (double)h->stepSize;

                            if (((leaderSyn - kMatch) & 1) != 0)
                                basePhase += SAF_PId;
                            if (!isfinite(omegaStep))
                                omegaStep = 0.0;
                            leadPhase = pl_sparta_wrap_phase(basePhase + omegaStep);
                        } else {
                            leadPhase = pl_sparta_wrap_phase(
                                (double)h->gLastPhase[ch][peakA]
                                + ((((peakA - leaderSyn) & 1) != 0)
                                   ? SAF_PId : 0.0));
                        }
                        if (!isfinite(leadPhase))
                            leadPhase = 0.0;
                        h->gSumPhase[ch][leaderSyn] = leadPhase;
                    }

                    /* E.1: Folgebins an ihre (fortgeschriebene) Gebiets-Spitze
                       koppeln inkl. Fenstermitten-Paritaet zwischen Analyse-
                       und Synthese-Abstand. */
                    for (k = 0; k <= fftFrameSize2; k++) {
                        double fk, fPeak, rel, locked;
                        int src, peakB, leaderSyn;

                        magn = h->gSynMagn[ch][k];

                        if (h->phaseLockMode == SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION) {
                            src = h->gGebietSrc[ch][k];
                            if (src < 0) {
                                h->gWorkMag[k] = 0.0f;
                                h->gWorkPhase[k] = 0.0f;
                                continue;
                            }
                            peakB = h->gAnaLeader[ch][src];
                            leaderSyn = h->gGebietLeadSyn[ch][k];
                            if (leaderSyn < 0)
                                leaderSyn = 0;
                            if (leaderSyn > fftFrameSize2)
                                leaderSyn = fftFrameSize2;

                            phase = (float)h->gSumPhase[ch][k];
                            if (leaderSyn != k && peakB >= 0 &&
                                h->gGebietSrc[ch][leaderSyn] == peakB &&
                                h->gSynMagn[ch][leaderSyn] > 1e-12f) {
                                rel = pl_sparta_wrap_phase(
                                        (double)h->gLastPhase[ch][src]
                                      - (double)h->gLastPhase[ch][peakB]);
                                if ((((src - peakB) - (k - leaderSyn)) & 1) != 0)
                                    rel += SAF_PId;
                                locked = pl_sparta_wrap_phase(
                                        h->gSumPhase[ch][leaderSyn] + rel);
                                if (isfinite(locked)) {
                                    phase = (float)locked;
                                    h->gSumPhase[ch][k] = locked;
                                }
                            }

                            if (fenv != NULL)
                                magn *= fenv[k] * fenvInv;

                            h->gWorkMag[k] = magn;
                            h->gWorkPhase[k] = phase;
                            continue;
                        }

                        fk = pl_sparta_bin_factor(h, k, fftFrameSize2,
                                                  fStart, fEnd);

                        if (fenv != NULL)
                            magn *= fenv[k] * fenvInv;

                        src = (int)round((double)k / fk);
                        if (src < 0)
                            src = 0;
                        if (src > fftFrameSize2)
                            src = fftFrameSize2;
                        peakB = h->gAnaLeader[ch][src];

                        phase = (float)h->gSumPhase[ch][k];
                        if (peakB >= 0) {
                            fPeak = pl_sparta_bin_factor(h, peakB, fftFrameSize2,
                                                         fStart, fEnd);
                            leaderSyn = (int)round((double)peakB * fPeak);
                            if (leaderSyn < 0)
                                leaderSyn = 0;
                            if (leaderSyn > fftFrameSize2)
                                leaderSyn = fftFrameSize2;

                            if (leaderSyn != k &&
                                h->gSynMagn[ch][leaderSyn] > 1e-12f) {
                                rel = pl_sparta_wrap_phase(
                                        (double)h->gLastPhase[ch][src]
                                      - (double)h->gLastPhase[ch][peakB]);
                                if ((((src - peakB) - (k - leaderSyn)) & 1) != 0)
                                    rel += SAF_PId;
                                locked = pl_sparta_wrap_phase(
                                        h->gSumPhase[ch][leaderSyn] + rel);
                                if (isfinite(locked)) {
                                    phase = (float)locked;
                                    h->gSumPhase[ch][k] = locked;
                                }
                            }
                        }

                        h->gWorkMag[k] = magn;
                        h->gWorkPhase[k] = phase;
                    }

                    /* Vorframe-Snapshot konsistent mit Pre-Formant gSynMagn */
                    for (k = 0; k <= fftFrameSize2; k++) {
                        h->gPrevSynPhase[ch][k] = h->gSumPhase[ch][k];
                        h->gPrevSynMagn[ch][k] = h->gSynMagn[ch][k];
                    }
                    h->gPrevSynValid[ch] = 1;
                }

                /* WP-113: Spectral Voice Character. Glottis-Tilt VOR
                 * polar->cart, Pre-Formant-Luftband danach. Bei
                 * vcEffAmount == 0 laeuft exakt der bisherige Pfad. */
                const int vcOn = (h->formantMode
                                  != SPARTA_PITCH_SHIFT_FORMANT_IGNORE
                                  && h->vcEffAmount > 1.0e-6f) ? 1 : 0;
                double vcFlatEnergy = 0.0;
                if (!vcOn) {
                    if (ch == 0
                        && (h->vcTiltCurDb != 0.0f
                            || h->vcVoicedEnv != 0.0f)) {
                        h->vcTiltCurDb = 0.0f;
                        h->vcVoicedEnv = 0.0f;
                    }
                } else {
                    if (ch == 0) {
                        const double hopSec = (h->sampleRate > 0.0f)
                            ? ((double)h->stepSize / (double)h->sampleRate)
                            : 0.01;
                        double tiltCoef = 1.0 - exp(-hopSec / 0.020);
                        const float vTgt =
                            (h->vcVoiced != 0) ? 1.0f : 0.0f;
                        float vCoef;
                        if (tiltCoef < 0.0)
                            tiltCoef = 0.0;
                        if (tiltCoef > 1.0)
                            tiltCoef = 1.0;
                        h->vcTiltCurDb += (float)(
                            (double)(h->vcTiltTargetDb - h->vcTiltCurDb)
                            * tiltCoef);
                        if (!isfinite(h->vcTiltCurDb))
                            h->vcTiltCurDb = 0.0f;
                        vCoef = (vTgt > h->vcVoicedEnv)
                            ? (float)(1.0 - exp(-hopSec / 0.012))
                            : (float)(1.0 - exp(-hopSec / 0.020));
                        if (vCoef < 0.0f)
                            vCoef = 0.0f;
                        if (vCoef > 1.0f)
                            vCoef = 1.0f;
                        h->vcVoicedEnv += (vTgt - h->vcVoicedEnv) * vCoef;
                        if (!isfinite(h->vcVoicedEnv))
                            h->vcVoicedEnv = 0.0f;
                        if (h->vcVoicedEnv < 0.0f)
                            h->vcVoicedEnv = 0.0f;
                        if (h->vcVoicedEnv > 1.0f)
                            h->vcVoicedEnv = 1.0f;
                    }
                    if (fabsf(h->vcTiltCurDb) > 1.0e-3f
                        && h->gCosBin != NULL) {
                        const double gTilt = pow(10.0,
                            (double)h->vcTiltCurDb / 40.0);
                        const double K = h->vcTiltK;
                        const double a0 = 1.0 + gTilt * K;
                        const double b0 = (gTilt + K) / a0;
                        const double b1 = (K - gTilt) / a0;
                        const double a1 = (gTilt * K - 1.0) / a0;
                        const double num0 = b0 * b0 + b1 * b1;
                        const double num1 = 2.0 * b0 * b1;
                        const double den0 = 1.0 + a1 * a1;
                        const double den1 = 2.0 * a1;
                        for (k = 0; k <= fftFrameSize2; k++) {
                            const double cs = (double)h->gCosBin[k];
                            double mag2 = (num0 + num1 * cs)
                                        / (den0 + den1 * cs + 1.0e-30);
                            if (mag2 < 0.0)
                                mag2 = 0.0;
                            h->gWorkMag[k] *= (float)sqrt(mag2);
                        }
                    }
                    if (h->vcBreathGain > 1.0e-5f
                        && h->vcVoicedEnv > 1.0e-4f) {
                        for (k = 1; k <= fftFrameSize2; k++) {
                            const double m = (double)h->gSynMagn[ch][k];
                            vcFlatEnergy += m * m;
                        }
                    }
                }

                /* WP-88a: das fertige Synthesespektrum in EINEM Batch zurueck
                   in kartesische Form. Alle vier Synthese-Zweige (Aus,
                   Transient, Gebiet, Phase-Lock) haben ihre Betraege/Phasen
                   vorher in die vorallokierten Arbeitspuffer geschrieben;
                   cosf/sinf entfallen im Einzelbin-Pfad. */
                pl_simd_polar_to_cart(h->gWorkMag, h->gWorkPhase,
                                      fftFrameSize2 + 1,
                                      (float*)h->gFFTworksp_fd[ch]);

                /* WP-113: Pre-Formant-Luftband-Hauch NACH polar->cart und VOR
                 * der anaEnergy-Normierung. Umgeht den Glottis-Tilt absichtlich
                 * (wie in pl_voice_char.c) und wird bei Preserve von fenv
                 * geformt. */
                if (vcOn && h->vcBreathGain > 1.0e-5f
                    && h->vcVoicedEnv > 1.0e-4f
                    && isfinite(vcFlatEnergy)
                    && vcFlatEnergy > 1.0e-10
                    && h->gAirBandShape != NULL
                    && h->vcAirHiBin >= h->vcAirLoBin) {
                    const float airRms = sqrtf((float)vcFlatEnergy)
                        * h->vcBreathGain * h->vcVoicedEnv
                        * PL_SPARTA_VC_K_AIR * 1.2247449f;
                    for (k = h->vcAirLoBin; k <= h->vcAirHiBin; ++k) {
                        float nMag = airRms * h->gAirBandShape[k];
                        float u, v, re, im;
                        if (fenv != NULL)
                            nMag *= fenv[k] * fenvInv;
                        if (!(nMag > 0.0f) || !isfinite(nMag))
                            continue;
                        u = pl_sparta_vc_rand(&h->vcRng);
                        v = pl_sparta_vc_rand(&h->vcRng);
                        re = crealf(h->gFFTworksp_fd[ch][k]) + nMag * u;
                        im = cimagf(h->gFFTworksp_fd[ch][k]) + nMag * v;
                        h->gFFTworksp_fd[ch][k] = cmplxf(re, im);
                    }
                }

                /* WP-60: Pegelneutralitaet. Die Begradigung + Wiederanwendung
                 * kann den Pegel je nach Faktor um mehrere dB verschieben.
                 * Deshalb das fertige Synthesespektrum auf die Energie des
                 * Analyse-Frames zurueckskalieren (Skalar je Frame; die
                 * Berglage bleibt unberuehrt). Nur bei aktiver Formant-Stufe. */
                if (h->formantMode != SPARTA_PITCH_SHIFT_FORMANT_IGNORE
                    && anaEnergy > 0.0) {
                    double e1 = 0.0;
                    float s;

                    for (k = 0; k <= fftFrameSize2; k++) {
                        const float re = crealf(h->gFFTworksp_fd[ch][k]);
                        const float im = cimagf(h->gFFTworksp_fd[ch][k]);

                        e1 += (double)re * re + (double)im * im;
                    }
                    if (e1 > 1e-30) {
                        s = (float)sqrt(anaEnergy / e1);
                        if (s > 4.0f)
                            s = 4.0f;
                        if (s < 0.25f)
                            s = 0.25f;
                        if (s != 1.0f) {
                            for (k = 0; k <= fftFrameSize2; k++) {
                                const float re = crealf(h->gFFTworksp_fd[ch][k]);
                                const float im = cimagf(h->gFFTworksp_fd[ch][k]);

                                h->gFFTworksp_fd[ch][k] = cmplxf(re * s, im * s);
                            }
                        }
                    }
                }

                if (h->bandMaskEnabled && h->bandGain != NULL) {
                    for (k = 0; k <= fftFrameSize2; k++) {
                        const float g = h->bandGain[k];
                        const float re = crealf(h->gFFTworksp_fd[ch][k]);
                        const float im = cimagf(h->gFFTworksp_fd[ch][k]);

                        h->gFFTworksp_fd[ch][k] = cmplxf(re * g, im * g);
                    }
                }

                /* WP-85b: reelle Rueckwaerts-FFT statt komplexer IFFT.
                 * pl_rfft_backward ergaenzt die konjugierten Negativfrequenzen
                 * selbst (Faktor 2 fuer die Innen-Bins 1..N/2-1, Faktor 1 fuer
                 * DC und Nyquist). Die Synthese oben traegt fuer die Innen-Bins
                 * den Faktor 2 bereits in magn (2*sqrt(...)), fuer DC/Nyquist
                 * nicht — dort wird er hier gesetzt. Das OLA bekommt danach
                 * 0.5x, damit das Ergebnis exakt der bisherigen einseitigen
                 * komplexen IFFT entspricht. */
                h->gFFTworksp_fd[ch][0] =
                    cmplxf(2.0f * crealf(h->gFFTworksp_fd[ch][0]), 0.0f);
                h->gFFTworksp_fd[ch][fftFrameSize2] =
                    cmplxf(2.0f * crealf(h->gFFTworksp_fd[ch][fftFrameSize2]),
                           0.0f);

                pl_rfft_backward(h->hFFT, h->gFFTworksp_fd[ch],
                                 h->gFFTworksp_td[ch]);

                for (k = 0; k < h->fftFrameSize; k++) {
                    /* COLA-Skalierung (1/sum(w^2)) statt 2/osamp; Denormals
                       werden hart auf 0 gesetzt */
                    float val = h->gOutputAccum[ch][k]
                              + 0.5f * h->olaScale * h->outputGain * h->window[k]
                                * h->gFFTworksp_td[ch][k];
                    if (fabsf(val) < 1e-30f)
                        val = 0.0f;
                    h->gOutputAccum[ch][k] = val;
                }

                for (k = 0; k < h->stepSize; k++)
                    h->gOutFIFO[ch][k] = h->gOutputAccum[ch][k];

                /* shift accumulator */
                memmove(h->gOutputAccum[ch], h->gOutputAccum[ch] + (h->stepSize),
                        h->fftFrameSize * sizeof(float));

                /* move input FIFO */
                for (k = 0; k < h->inFifoLatency; k++)
                    h->gInFIFO[ch][k] = h->gInFIFO[ch][k + h->stepSize];
            }
        }
    }
}

void sparta_pitchShift_setSmoothingTimeSec(void* hSmb, double tauSec)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h != NULL)
        /* WP-32b: nur den Wunsch atomar hinterlegen; die Anwendung erfolgt
         * im Audio-Thread am Blockanfang (kein geteiltes `double`). */
        PL_SPARTA_STORE_D(&h->smoothingTauPending,
                          (tauSec > 0.0) ? tauSec : 0.0);
}

void sparta_pitchShift_setBinAxisInterpolation(void* hSmb, int enable)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h != NULL)
        h->binAxisInterp = enable ? 1 : 0;
}

void sparta_pitchShift_setPhaseLockMode(void* hSmb, int mode)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    h->phaseLockMode = mode;
}

void sparta_pitchShift_setPhaseLock(void* hSmb, int enable)
{
    sparta_pitchShift_setPhaseLockMode(hSmb,
        enable ? SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL
               : SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF);
}

int sparta_pitchShift_debug_lastPeakCount(void* hSmb)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    return (h != NULL) ? h->lastPeakCount : 0;
}

int sparta_pitchShift_debug_lastTransientCount(void* hSmb)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    return (h != NULL) ? h->lastTransientCount : 0;
}

void sparta_pitchShift_setOutputTrimDb(void* hSmb, float trimDb)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h != NULL && isfinite(trimDb))
        h->outputGain = powf(10.0f, trimDb / 20.0f);
}

void sparta_pitchShift_resetFactor(void* hSmb, float factor)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    double f = (double)factor;

    if (h == NULL)
        return;
    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < SPARTA_PITCH_SHIFT_MIN_FACTOR)
        f = SPARTA_PITCH_SHIFT_MIN_FACTOR;
    if (f > SPARTA_PITCH_SHIFT_MAX_FACTOR)
        f = SPARTA_PITCH_SHIFT_MAX_FACTOR;

    h->logFactorCur = log2(f);
    h->factorCur = exp2(h->logFactorCur);
    h->factorPrevFrame = h->factorCur; /* kein Glide vom Default aus */
    h->frameFStart = h->factorCur;
    h->frameFEnd = h->factorCur;
    h->pitchShiftFactor = (float)h->factorCur;
}

float sparta_pitchShift_getSmoothedFactor(void* hSmb)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    return (h != NULL) ? (float)h->factorCur : 1.0f;
}

void sparta_pitchShift_setFormantMode(void* hSmb, int mode)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;
    /* Reines Flag. Die Huellkurven-Puffer sind in create() vorallokiert; es
     * wird weder allokiert noch gesperrt. IGNORE laesst den Rechenpfad
     * vollstaendig unberuehrt (siehe sparta_pitchShift_apply). */
    h->formantMode = mode;
}

int sparta_pitchShift_getFormantMode(void* hSmb)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h == NULL)
        return SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    return h->formantMode;
}

void sparta_pitchShift_setVoiceChar(void* hSmb,
                                    float effAmount01,
                                    float tiltDb,
                                    float breathGain,
                                    int voiced,
                                    uint32_t slotSeed)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h == NULL)
        return;
    if (!isfinite(effAmount01))
        effAmount01 = 0.0f;
    if (effAmount01 < 0.0f)
        effAmount01 = 0.0f;
    if (effAmount01 > 1.0f)
        effAmount01 = 1.0f;
    if (!isfinite(tiltDb))
        tiltDb = 0.0f;
    if (tiltDb < -18.0f)
        tiltDb = -18.0f;
    if (tiltDb > 14.0f)
        tiltDb = 14.0f;
    if (!isfinite(breathGain))
        breathGain = 0.0f;
    if (breathGain < 0.0f)
        breathGain = 0.0f;
    if (breathGain > 0.90f)
        breathGain = 0.90f;
    h->vcEffAmount = effAmount01;
    h->vcTiltTargetDb = tiltDb;
    h->vcBreathGain = breathGain;
    h->vcVoiced = voiced ? 1 : 0;
    /* CRITICAL: Seed nur EINMAL pro Stimmen-Slot binden; niemals pro Block
     * neu setzen (sonst wuerde das Rauschen jedes Frames identisch starten). */
    if (slotSeed != 0u && slotSeed != h->vcSeedInit) {
        h->vcSeedInit = slotSeed;
        h->vcRng = slotSeed;
    }
}

void sparta_pitchShift_setFormantScale(void* hSmb, float scale)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h == NULL)
        return;
    if (!isfinite(scale))
        scale = 1.0f;
    if (scale < 0.5f)
        scale = 0.5f;
    if (scale > 2.0f)
        scale = 2.0f;
    h->formantScale = scale;
}

float sparta_pitchShift_getFormantScale(const void* hSmb)
{
    const sparta_pitchShift_data *h = (const sparta_pitchShift_data*)(hSmb);
    return (h != NULL) ? h->formantScale : 1.0f;
}

void sparta_pitchShift_setFormantShift(void* hSmb, float ratio)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0f;
    if (ratio < 0.0f)
        ratio = 0.0f;
    if (ratio > 1.0f)
        ratio = 1.0f;
    h->formantShift = ratio;
}

float sparta_pitchShift_getFormantShift(const void* hSmb)
{
    const sparta_pitchShift_data *h = (const sparta_pitchShift_data*)(hSmb);
    return (h != NULL) ? h->formantShift : 1.0f;
}

void sparta_pitchShift_setFormantMix(void* hSmb, float mix)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    if (h == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0f;
    if (mix < 0.0f)
        mix = 0.0f;
    if (mix > 1.0f)
        mix = 1.0f;
    h->formantMix = mix;
}

float sparta_pitchShift_getFormantMix(const void* hSmb)
{
    const sparta_pitchShift_data *h = (const sparta_pitchShift_data*)(hSmb);
    return (h != NULL) ? h->formantMix : 1.0f;
}

void sparta_pitchShift_setDetectedF0(void* hSmb, float f0Hz)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);

    if (h == NULL || h->formant == NULL)
        return;
    pl_formant_set_f0(h->formant, f0Hz);
}

double sparta_pitchShift_debug_maxAbsSumPhase(void* hSmb)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    double maxAbs = 0.0;
    int ch, k;

    if (h == NULL)
        return 0.0;
    for (ch = 0; ch < h->nCH; ch++) {
        for (k = 0; k <= h->fftFrameSize / 2; k++) {
            double v = fabs(h->gSumPhase[ch][k]);
            if (v > maxAbs)
                maxAbs = v;
        }
    }
    return maxAbs;
}

void sparta_pitchShift_setOutputBandMask(void* hSmb,
                                         int mode,
                                         float fLoHz,
                                         float fHiHz)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    int k, n2;
    double binHz, lo, hi;

    if (h == NULL || h->bandGain == NULL)
        return;

    n2 = h->fftFrameSize / 2;
    if (mode != SPARTA_PITCH_SHIFT_BAND_MASK_LOW
        && mode != SPARTA_PITCH_SHIFT_BAND_MASK_HIGH) {
        h->bandMaskEnabled = 0;
        for (k = 0; k <= n2; k++)
            h->bandGain[k] = 1.0f;
        return;
    }

    lo = (isfinite(fLoHz) && fLoHz > 0.0f) ? (double)fLoHz : 0.0;
    hi = (isfinite(fHiHz) && fHiHz > (float)lo) ? (double)fHiHz : lo;
    binHz = (h->fftFrameSize > 0)
        ? ((double)h->sampleRate / (double)h->fftFrameSize)
        : 0.0;

    {
        const float gLow  = (mode == SPARTA_PITCH_SHIFT_BAND_MASK_LOW) ? 1.0f : 0.0f;
        const float gHigh = (mode == SPARTA_PITCH_SHIFT_BAND_MASK_LOW) ? 0.0f : 1.0f;
        int kLo = (int)floor(lo / binHz) - 1;
        int kHi = (int)ceil(hi / binHz) + 1;
        if (kLo < -1) kLo = -1;
        if (kLo > n2) kLo = n2;
        if (kHi < 0)  kHi = 0;
        if (kHi > n2 + 1) kHi = n2 + 1;

        for (k = 0; k <= kLo; k++) {
            h->bandGain[k] = gLow;
        }
        for (; k < kHi; k++) {
            double f = (double)k * binHz;
            double g;

            if (f <= lo) {
                g = (double)gLow;
            } else if (f >= hi) {
                g = (double)gHigh;
            } else {
                double u = (f - lo) / (hi - lo);
                double c = 0.5 * (1.0 + cos(SAF_PId * u));
                g = (mode == SPARTA_PITCH_SHIFT_BAND_MASK_LOW) ? c : (1.0 - c);
            }
            h->bandGain[k] = (float)g;
        }
        for (; k <= n2; k++) {
            h->bandGain[k] = gHigh;
        }
    }
    h->bandMaskEnabled = 1;
}

void sparta_pitchShift_setHopPhaseOffset(void* hSmb, int offsetSamples)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    int ch;

    if (h == NULL || h->gRover == NULL)
        return;

    if (h->stepSize <= 1) {
        offsetSamples = 0;
    } else {
        if (offsetSamples < 0)
            offsetSamples = 0;
        if (offsetSamples > h->stepSize - 1)
            offsetSamples = h->stepSize - 1;
    }

    h->hopPhaseOffset = offsetSamples;
    /* Startphase sofort uebernehmen, damit auch ein noch nicht gelaufener
       Zustand korrekt staggered. Die Latenz bleibt fftFrameSize. */
    for (ch = 0; ch < h->nCH; ch++)
        h->gRover[ch] = h->inFifoLatency + h->hopPhaseOffset;
}

void sparta_pitchShift_reset(void* hSmb)
{
    sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
    int ch, p, n2;

    if (h == NULL)
        return;

    n2 = h->fftFrameSize / 2;
    for (ch = 0; ch < h->nCH; ch++) {
        /* WP-85: Hop-Offset MUSS erhalten bleiben, sonst synchronisieren
           reaktivierte Stimmen wieder auf denselben Block (Burst). */
        h->gRover[ch] = h->inFifoLatency + h->hopPhaseOffset;
        memset(h->gInFIFO[ch], 0, (size_t)h->fftFrameSize * sizeof(float));
        memset(h->gOutFIFO[ch], 0, (size_t)h->fftFrameSize * sizeof(float));
        memset(h->gOutputAccum[ch], 0, (size_t)(2 * h->fftFrameSize) * sizeof(float));
        memset(h->gLastPhase[ch], 0, (size_t)(n2 + 1) * sizeof(float));
        memset(h->gSumPhase[ch], 0, (size_t)(n2 + 1) * sizeof(double));
        memset(h->gAnaFreq[ch], 0, (size_t)h->fftFrameSize * sizeof(float));
        memset(h->gAnaMagn[ch], 0, (size_t)h->fftFrameSize * sizeof(float));
        memset(h->gSynFreq[ch], 0, (size_t)h->fftFrameSize * sizeof(float));
        memset(h->gSynMagn[ch], 0, (size_t)h->fftFrameSize * sizeof(float));
        memset(h->gSynFreqW[ch], 0, (size_t)h->fftFrameSize * sizeof(double));
        memset(h->gAnaLeader[ch], 0, (size_t)(n2 + 1) * sizeof(int));
        memset(h->gPrevSynPhase[ch], 0, (size_t)(n2 + 1) * sizeof(double));
        memset(h->gPrevSynMagn[ch], 0, (size_t)(n2 + 1) * sizeof(float));
        memset(h->gPrevAnaMagn[ch], 0, (size_t)(n2 + 1) * sizeof(float));
        for (p = 0; p <= n2; p++) {
            h->gGebietSrc[ch][p] = -1;
            h->gGebietLeadSyn[ch][p] = p;
        }
        h->gPrevSynValid[ch] = 0;
        h->gPrevAnaValid[ch] = 0;
        h->gFluxEma[ch] = 0.0f;
        h->gRmsEma[ch] = 0.0f;
        h->gPrevEnergy[ch] = 0.0f;
        h->gTransientCooldown[ch] = 0;
        h->gTdRmsEma[ch] = 0.0f;
        h->gTdPrevSubRms[ch] = 0.0f;
        h->gTdCooldown[ch] = 0;
        h->gTdTransPos[ch] = -1;
        h->gTdPrimed[ch] = 0;
    }
    h->lastPeakCount = 0;
    h->lastTransientCount = 0;
    /* WP-113: geglaettete Character-Zustaende loesen; vcSeedInit bleibt
     * erhalten, damit reaktivierte Stimmen dekorreliert bleiben. */
    h->vcTiltCurDb = 0.0f;
    h->vcVoicedEnv = 0.0f;
    h->vcRng = h->vcSeedInit;
    /* WP-90b: Reaktivierte Stimmen starten mit fester Geometrie, bis der
     * naechste aktive Frame einen Grundton liefert. */
    if (h->formant != NULL)
        pl_formant_set_f0(h->formant, 0.0f);
}
