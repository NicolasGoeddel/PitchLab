/*
 * PitchLab - Pitch-synchrone FFT-Engine, Implementierung.
 *
 * Siehe pl_psync.h fuer die Konstruktion. Reines C11, nutzt nur pl_fft.h.
 * Puffer werden ausschliesslich in create()/prepare() angelegt; im Audio-Pfad
 * wird weder allokiert noch geloggt noch gelockt.
 *
 * VERARBEITUNGSMODELL (pro Kanal)
 *   - Ein Ring haelt die letzte Frame-Eingabe. Jeder Hop wird ein Frame
 *     gebildet: Hann-Fenster der LAENGE L (L folgt der Periode, gedeckelt
 *     durch die Obergrenze). Die FFT-Groesse Ncur ist die kleinste
 *     vorallokierte Zweierpotenz >= L (also >= der Fensterlaenge) und wird
 *     pro Frame aus dem Satz fftSet gewaehlt - kein FFT-Create im Audio-Pfad.
 *     Dadurch kostet ein hoher Ton (kleines L, kleiner Hop, viele Frames/s)
 *     pro Frame entsprechend weniger, statt mit voller Obergroessen-FFT.
 *   - Phasen-Akkumulation je Analyse-Bin, fraktionales Bin-Mapping (Quelle
 *     k -> Ziel k*Faktor), Overlap-Add mit Hann-Synthesefenster.
 *   - Normierung ueber die Summe der Fensterquadrate an jeder Ausgangsposition
 *     (kein festes 2/osamp), damit beliebige Hops sauber rekonstruieren.
 *
 * LATENZ
 *   Die gemeldete Latenz ist an die OBERGRENZE gekoppelt: delay = NfftMax +
 *   maxHop (NfftMax = Zweierpotenz >= capSamples). Die aktuelle, kleinere
 *   Frame-FFT aendert daran nichts - der Ausgleichspuffer verzoegert weiter
 *   nach der Obergrenze. Deshalb bleiben gemeldete Latenz und Impuls-Einsatz
 *   bei jeder Tonhoehe identisch (Default 40 ms -> 2048 + 961 = 3009 Samples).
 */

#include "pl_psync.h"
#include "pl_fft.h"     /* float_complex, pl_fft_* */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef PL_PSYNC_PI
#define PL_PSYNC_PI ( 3.14159265358979323846 )
#endif

#define PL_PSYNC_MAX_CHANNELS ( 2 )

/* Vorallokierter Satz von FFT-Groessen (Zweierpotenzen 64 .. Obergrenze).
 * 16 Stufen decken bis 64 << 15 = 2.097.152 Samples ab. */
#define PL_PSYNC_MAX_LEVELS   ( 16 )
#define PL_PSYNC_MIN_NFFT     ( 64 )

/* Ein Kanal-Zustand. Alle Zeitzaehler sind pro Kanal, laufen aber wegen
 * identischer Eingabelaenge synchron. */
typedef struct {
    float*  inRing;      /* ringSize: letzte Nfft Eingabe                 */
    float*  acc;         /* ringSize: Overlap-Add-Akkumulator             */
    float*  norm;        /* ringSize: Summe der Fensterquadrate           */
    float*  lastPhase;   /* Nfft/2+1                                      */
    double* sumPhase;    /* Nfft/2+1                                      */
    int     cin;         /* Schreibposition im Ring                       */
    long long nIn;       /* Anzahl je eingegebener Samples               */
    int     hopCount;    /* Samples seit dem letzten Frame               */
    int     curNfft;     /* FFT-Groesse des zuletzt verarbeiteten Frames  */
    long long lastEmitted; /* naechster auszugebender absoluter Index     */
} PL_PsyncChan;

struct PL_Psync {
    double sr;
    int    nCh;
    int    maxBlock;
    int    windowMs;

    int    capSamples;   /* Fensterobergrenze in Samples                 */
    int    Nfft;         /* ALLOKATIONS-FFT (Zweierpotenz >= capSamples) */
    int    ringSize;     /* Akkumulator-/Ringlaenge (>= Nfft + maxHop)   */
    int    maxHop;       /* groesster moeglicher Hop (= delay-Anteil)    */
    int    delay;        /* feste Ausgabeverzoegerung = Nfft + maxHop    */

    double factor;
    double period;       /* aktuelle Periode in Samples (<=0 = unvoiced) */

    /* Vorallokierter FFT-Satz: pro Frame wird die kleinste Groesse gewaehlt,
     * die das aktuelle Fenster (L) fasst. Kein pl_fft_create im Audio-Pfad. */
    void*  fftSet[PL_PSYNC_MAX_LEVELS];
    int    fftSetN[PL_PSYNC_MAX_LEVELS];
    int    fftLevels;

    float_complex* td;    /* Puffer in ALLOKATIONS-Groesse (Nfft)         */
    float_complex* fd;
    float_complex* syn;
    float*         win;   /* Nfft: Analysier/Synthese-Fenster (0..L-1 belegt) */

    /* zuletzt benutzte Geometrie (Diagnose) */
    int lastL;
    int lastHop;
    int lastNfft;        /* FFT-Groesse des zuletzt verarbeiteten Frames  */

    PL_PsyncChan ch[PL_PSYNC_MAX_CHANNELS];
};

/* Wickelt einen Phasenwert nach [-pi, pi). */
static double psync_wrap_pi(double x)
{
    return x - 2.0 * PL_PSYNC_PI * floor((x + PL_PSYNC_PI) / (2.0 * PL_PSYNC_PI));
}

int pl_psync_cap_samples(int windowMs, double sampleRate)
{
    double v;
    if (sampleRate <= 0.0)
        sampleRate = 48000.0;
    if (windowMs <= 0)
        windowMs = 1;
    v = (double)windowMs * 0.001 * sampleRate;
    if (v < 64.0)
        v = 64.0;
    return (int)(v + 0.5);
}

static int psync_nfft_for_cap(int capSamples)
{
    int n = 64;
    if (capSamples < 64)
        capSamples = 64;
    while (n < capSamples)
        n <<= 1;
    return n;
}

int pl_psync_nominal_latency(int windowMs, double sampleRate)
{
    int cap = pl_psync_cap_samples(windowMs, sampleRate);
    int nfft = psync_nfft_for_cap(cap);
    int maxHop = (cap / 2) + 1;
    return nfft + maxHop;
}

static void psync_free_buffers(PL_Psync* p)
{
    int c;
    if (p == NULL)
        return;
    for (c = 0; c < PL_PSYNC_MAX_CHANNELS; ++c) {
        free(p->ch[c].inRing);
        free(p->ch[c].acc);
        free(p->ch[c].norm);
        free(p->ch[c].lastPhase);
        free(p->ch[c].sumPhase);
        p->ch[c].inRing = NULL;
        p->ch[c].acc = NULL;
        p->ch[c].norm = NULL;
        p->ch[c].lastPhase = NULL;
        p->ch[c].sumPhase = NULL;
    }
    free(p->win);
    p->win = NULL;
    free(p->td);
    p->td = NULL;
    free(p->fd);
    p->fd = NULL;
    free(p->syn);
    p->syn = NULL;
    for (c = 0; c < PL_PSYNC_MAX_LEVELS; ++c) {
        if (p->fftSet[c] != NULL)
            pl_fft_destroy(&p->fftSet[c]);
        p->fftSet[c] = NULL;
        p->fftSetN[c] = 0;
    }
    p->fftLevels = 0;
}

/* Konfiguriert die Geometrie und allokiert alle Puffer (Control-Thread). */
static int psync_configure(PL_Psync* p, double sampleRate, int nChannels,
                           int maxBlock, int windowMs)
{
    int c, half;

    if (p == NULL)
        return 0;
    if (sampleRate <= 0.0)
        sampleRate = 48000.0;
    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_PSYNC_MAX_CHANNELS) nChannels = PL_PSYNC_MAX_CHANNELS;
    if (maxBlock < 1) maxBlock = 1;
    if (windowMs < 1) windowMs = 1;

    psync_free_buffers(p);

    p->sr = sampleRate;
    p->nCh = nChannels;
    p->maxBlock = maxBlock;
    p->windowMs = windowMs;
    p->capSamples = pl_psync_cap_samples(windowMs, sampleRate);
    p->Nfft = psync_nfft_for_cap(p->capSamples);
    p->maxHop = (p->capSamples / 2) + 1;
    p->ringSize = 2 * p->Nfft + 2 * p->maxHop + 8;
    p->delay = p->Nfft + p->maxHop;
    half = p->Nfft / 2;
    p->lastNfft = p->Nfft;

    /* FFT-Satz vorallokieren: alle Zweierpotenzen 64 .. Nfft. */
    p->fftLevels = 0;
    {
        int n;
        for (n = PL_PSYNC_MIN_NFFT; n <= p->Nfft && p->fftLevels < PL_PSYNC_MAX_LEVELS;
             n <<= 1) {
            if (!pl_fft_create(&p->fftSet[p->fftLevels], n)) {
                psync_free_buffers(p);
                return 0;
            }
            p->fftSetN[p->fftLevels] = n;
            p->fftLevels++;
        }
        if (p->fftLevels == 0) {
            psync_free_buffers(p);
            return 0;
        }
    }

    p->win = (float*)calloc((size_t)p->Nfft, sizeof(float));
    p->td  = (float_complex*)calloc((size_t)p->Nfft, sizeof(float_complex));
    p->fd  = (float_complex*)calloc((size_t)p->Nfft, sizeof(float_complex));
    p->syn = (float_complex*)calloc((size_t)p->Nfft, sizeof(float_complex));
    if (p->win == NULL || p->td == NULL || p->fd == NULL || p->syn == NULL) {
        psync_free_buffers(p);
        return 0;
    }

    for (c = 0; c < PL_PSYNC_MAX_CHANNELS; ++c) {
        PL_PsyncChan* q = &p->ch[c];
        q->inRing    = (float*)calloc((size_t)p->ringSize, sizeof(float));
        q->acc       = (float*)calloc((size_t)p->ringSize, sizeof(float));
        q->norm      = (float*)calloc((size_t)p->ringSize, sizeof(float));
        q->lastPhase = (float*)calloc((size_t)(half + 1), sizeof(float));
        q->sumPhase  = (double*)calloc((size_t)(half + 1), sizeof(double));
        if (q->inRing == NULL || q->acc == NULL || q->norm == NULL ||
            q->lastPhase == NULL || q->sumPhase == NULL) {
            psync_free_buffers(p);
            return 0;
        }
    }

    pl_psync_reset(p);
    return 1;
}

PL_Psync* pl_psync_create(int nChannels, double sampleRate, int maxBlock,
                          int windowMs)
{
    PL_Psync* p = (PL_Psync*)calloc(1, sizeof(*p));
    if (p == NULL)
        return NULL;
    p->factor = 1.0;
    p->period = 0.0;
    p->lastL = 0;
    p->lastHop = 1;
    if (!psync_configure(p, sampleRate, nChannels, maxBlock, windowMs)) {
        free(p);
        return NULL;
    }
    return p;
}

void pl_psync_destroy(PL_Psync** p)
{
    if (p == NULL || *p == NULL)
        return;
    psync_free_buffers(*p);
    free(*p);
    *p = NULL;
}

void pl_psync_prepare(PL_Psync* p, double sampleRate, int nChannels,
                      int maxBlock, int windowMs)
{
    if (p == NULL)
        return;
    (void)psync_configure(p, sampleRate, nChannels, maxBlock, windowMs);
}

void pl_psync_reset(PL_Psync* p)
{
    int c;
    if (p == NULL)
        return;
    for (c = 0; c < PL_PSYNC_MAX_CHANNELS; ++c) {
        PL_PsyncChan* q = &p->ch[c];
        if (q->inRing != NULL)
            memset(q->inRing, 0, (size_t)p->ringSize * sizeof(float));
        if (q->acc != NULL)
            memset(q->acc, 0, (size_t)p->ringSize * sizeof(float));
        if (q->norm != NULL)
            memset(q->norm, 0, (size_t)p->ringSize * sizeof(float));
        if (q->lastPhase != NULL)
            memset(q->lastPhase, 0, (size_t)(p->Nfft / 2 + 1) * sizeof(float));
        if (q->sumPhase != NULL)
            memset(q->sumPhase, 0, (size_t)(p->Nfft / 2 + 1) * sizeof(double));
        q->cin = 0;
        q->nIn = 0;
        q->hopCount = 0;
        q->curNfft = 0;
        q->lastEmitted = 0;
    }
    p->lastL = 0;
    p->lastHop = 1;
    p->lastNfft = p->Nfft;
}

int pl_psync_latency(const PL_Psync* p)
{
    return (p != NULL) ? p->delay : 0;
}

int pl_psync_fft_size(const PL_Psync* p)
{
    if (p == NULL)
        return 0;
    /* Zuletzt tatsaechlich benutzte Groesse (kann < Allokations-Nfft sein). */
    return (p->lastNfft > 0) ? p->lastNfft : p->Nfft;
}

int pl_psync_window_samples(const PL_Psync* p)
{
    return (p != NULL) ? p->lastL : 0;
}

int pl_psync_hop_samples(const PL_Psync* p)
{
    return (p != NULL) ? p->lastHop : 0;
}

void pl_psync_set_period(PL_Psync* p, float periodSamples)
{
    if (p == NULL)
        return;
    p->period = (periodSamples > 0.0f) ? (double)periodSamples : 0.0;
}

void pl_psync_set_factor(PL_Psync* p, float factor)
{
    double f;
    if (p == NULL)
        return;
    f = (double)factor;
    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < PL_PSYNC_MIN_FACTOR)
        f = PL_PSYNC_MIN_FACTOR;
    if (f > PL_PSYNC_MAX_FACTOR)
        f = PL_PSYNC_MAX_FACTOR;
    p->factor = f;
}

/* Berechnet Fensterlaenge L und Hop aus der aktuellen Periode, gedeckelt durch
 * die Fensterobergrenze. Unvoiced/unklar -> sichere Referenzperiode. */
static void psync_geometry(const PL_Psync* p, int* outL, int* outHop)
{
    double P = (p->period > 0.0)
                   ? p->period
                   : ((p->sr > 0.0) ? p->sr / (double)PL_PSYNC_FALLBACK_HZ
                                    : 240.0);
    int L = (int)((double)PL_PSYNC_PERIODS * P + 0.5);
    int hop = (int)(0.5 * P + 0.5);

    if (L < 16)
        L = 16;
    if (L > p->capSamples)
        L = p->capSamples;
    if (L > p->Nfft)
        L = p->Nfft;

    if (hop < 1)
        hop = 1;
    if (hop > p->maxHop)
        hop = p->maxHop;
    if (hop > L / 2)
        hop = L / 2;
    if (hop < 1)
        hop = 1;

    *outL = L;
    *outHop = hop;
}

/* Waehlt die kleinste vorallokierte FFT-Groesse, die das Fenster L fasst.
 * Die Frequenzaufloesung wird allein durch die Fensterlaenge L bestimmt (die
 * FFT darf nur nicht KLEINER als L sein). Damit sinkt die FFT-Groesse bei
 * hohen Toenen auf das fuer L noetige Mass, ohne Aufloesung zu verlieren. */
static int psync_pick_level(const PL_Psync* p, int L)
{
    int li;
    for (li = 0; li < p->fftLevels; ++li) {
        if (p->fftSetN[li] >= L)
            return li;
    }
    return (p->fftLevels > 0) ? (p->fftLevels - 1) : 0;
}

/* Bildet und verarbeitet einen Frame fuer einen Kanal (Audio-Thread).
 * Ncur/fft = fuer dieses Fenster gewaehlte FFT-Groesse und ihr Handle. */
static void psync_run_frame(PL_Psync* p, PL_PsyncChan* q, int ch,
                            int L, int hop, int Ncur, void* fft)
{
    const int half = Ncur / 2;
    long long frameStart = q->nIn - Ncur; /* absoluter Index des aeltesten Samples */
    int i, k;

    /* Wechselt die FFT-Groesse, aendert sich die Bin-Frequenz (k*sr/Ncur); die
     * Phasenhistorie ist dann nicht mehr sinnvoll -> einmalig neu starten. */
    if (q->curNfft != Ncur) {
        memset(q->lastPhase, 0, (size_t)(p->Nfft / 2 + 1) * sizeof(float));
        memset(q->sumPhase, 0, (size_t)(p->Nfft / 2 + 1) * sizeof(double));
        q->curNfft = Ncur;
    }

    /* Analysefenster (Hann der Laenge L, Rest 0) und Fensterung. */
    for (i = 0; i < Ncur; ++i) {
        float w = 0.0f;
        float x = 0.0f;
        int rp;
        if (i < L)
            w = 0.5f - 0.5f * (float)cos(2.0 * PL_PSYNC_PI * (double)i / (double)L);
        p->win[i] = w;
        rp = (int)(((long long)q->cin - Ncur + i) % p->ringSize);
        if (rp < 0)
            rp += p->ringSize;
        x = q->inRing[rp] * w;
        p->td[i] = cmplxf(x, 0.0f);
    }

    pl_fft_forward(fft, p->td, p->fd);

    for (i = 0; i < Ncur; ++i)
        p->syn[i] = cmplxf(0.0f, 0.0f);

    for (k = 0; k <= half; ++k) {
        const double re = (double)crealf(p->fd[k]);
        const double im = (double)cimagf(p->fd[k]);
        const double mag = sqrt(re * re + im * im);
        const double phase = atan2(im, re);
        const double omega = 2.0 * PL_PSYNC_PI * (double)k / (double)Ncur;
        double synPhase, ppos;

        if (k == 0 || k == half) {
            q->lastPhase[k] = (float)phase;
            continue;
        }

        {
            const double dphi = psync_wrap_pi(phase - (double)q->lastPhase[k]
                                              - omega * (double)hop);
            q->lastPhase[k] = (float)phase;
            q->sumPhase[k] += p->factor * (omega * (double)hop + dphi);
        }
        synPhase = q->sumPhase[k];

        ppos = (double)k * p->factor;
        {
            int i0 = (int)floor(ppos);
            const double fr = ppos - (double)i0;
            int i1;

            if (i0 > half)
                continue;
            if (i0 < 0)
                i0 = 0;
            i1 = (i0 < half) ? (i0 + 1) : i0;

            p->syn[i0] += cmplxf((float)(mag * (1.0 - fr) * cos(synPhase)),
                                 (float)(mag * (1.0 - fr) * sin(synPhase)));
            if (i1 != i0 && fr > 0.0) {
                p->syn[i1] +=
                    cmplxf((float)(mag * fr * cos(synPhase)),
                           (float)(mag * fr * sin(synPhase)));
            }
        }
    }

    /* Hermitesche Symmetrie. */
    for (k = 1; k < half; ++k)
        p->syn[Ncur - k] = cmplxf(crealf(p->syn[k]), -cimagf(p->syn[k]));
    p->syn[0]    = cmplxf(crealf(p->syn[0]), 0.0f);
    p->syn[half] = cmplxf(crealf(p->syn[half]), 0.0f);

    pl_fft_backward(fft, p->syn, p->td);

    /* Overlap-Add mit Synthesefenster + Normierung. */
    for (i = 0; i < Ncur; ++i) {
        const float w = p->win[i];
        long long idx = frameStart + i;
        int pos = (int)(idx % p->ringSize);
        if (pos < 0)
            pos += p->ringSize;
        q->acc[pos]  += crealf(p->td[i]) * w;
        q->norm[pos] += w * w;
    }

    (void)ch;
}

void pl_psync_process(PL_Psync* p,
                      const float* const* in, float* const* out,
                      int nChannels, int nSamples)
{
    int L, hop, ch, s, Ncur;
    void* fft;

    if (p == NULL || in == NULL || out == NULL || nSamples <= 0)
        return;
    if (nChannels < 1) nChannels = 1;
    if (nChannels > p->nCh) nChannels = p->nCh;
    if (nSamples > p->maxBlock) nSamples = p->maxBlock;

    psync_geometry(p, &L, &hop);
    p->lastL = L;
    p->lastHop = hop;
    /* FFT-Groesse an das AKTUELLE Fenster koppeln (vorallokiert, kein Create). */
    {
        const int li = psync_pick_level(p, L);
        Ncur = p->fftSetN[li];
        fft  = p->fftSet[li];
        p->lastNfft = Ncur;
    }

    for (ch = 0; ch < nChannels; ++ch) {
        PL_PsyncChan* q = &p->ch[ch];
        const float* src = in[ch];
        float* dst = out[ch];

        for (s = 0; s < nSamples; ++s) {
            long long oi;
            int pos;
            float nv, val;

            q->inRing[q->cin] = (src != NULL) ? src[s] : 0.0f;
            q->cin++;
            if (q->cin >= p->ringSize)
                q->cin = 0;
            q->nIn++;
            q->hopCount++;

            if (q->hopCount >= hop) {
                psync_run_frame(p, q, ch, L, hop, Ncur, fft);
                q->hopCount = 0;
            }

            /* Feste, tonhoehenunabhaengige Ausgabeverzoegerung. */
            oi = q->nIn - 1 - p->delay;
            if (oi >= 0) {
                pos = (int)(oi % p->ringSize);
                if (pos < 0)
                    pos += p->ringSize;
                nv = q->norm[pos];
                val = (nv > 1.0e-8f) ? (q->acc[pos] / nv) : 0.0f;
                if (!isfinite(val))
                    val = 0.0f;
                if (fabsf(val) < 1.0e-30f)
                    val = 0.0f;
                dst[s] = val;
                /* Final gelesen: Position fuer spaetere Wiederverwendung leeren. */
                q->acc[pos] = 0.0f;
                q->norm[pos] = 0.0f;
                q->lastEmitted = oi + 1;
            } else {
                dst[s] = 0.0f;
            }
        }
    }
}
