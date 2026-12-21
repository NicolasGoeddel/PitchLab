/*
 * PitchLab - WP-110b: Voice Character (Residual-Timbre-Shaping)
 *
 * Arbeitsweise (Audiosignal):
 *   Das LPC-Residuum ist nach der Analyse hoehenbetont (Pre-Emphasis ~6 dB/oct
 *   ab 50 Hz). Genau dieses Signal wird nach dem Pitch-Shift geformt und
 *   danach in pl_lpc_synthesize() wieder de-emphasiert und durch den
 *   Vokaltrakt gefiltert. Die vier Stufen:
 *
 *   1. Glottis-Tilt: ein 1-Pol/1-Nullstellen-Shelf um 800 Hz. Tiefe Stimmen
 *      bekommen + (fester/heller), hohe Stimmen - (runder/weicher). Dazu kommt
 *      die per-Stimme-Zufallskoordinate (grosszuegige Spanne +-7.5 dB bei
 *      100 %, damit auch Unison/Fixed Stack individuell faechern).
 *   2. Bass-Grit: De-Emphasis -> RMS-normiertes, asymmetrisches tanh ->
 *      Re-Emphasis. Die De-Emphasis holt den echten Grundton aus der
 *      Hoehenbetonung, damit die Saettigung warme 2./3. Obertoene statt
 *      Hoehen-Intermodulation erzeugt; die Re-Emphasis entfernt den
 *      Gleichanteil automatisch. Die nichtlineare Differenz laeuft vor der
 *      Mischung durch ein 1-Pol-Tiefpass bei 2.5 kHz, damit die Saettigung
 *      nur warme Brust-Obertoene und kein HF-Knacken hinzufuegt.
 *   3. Bass-Fry: sanfte Sub-Perioden-AM bei f0/2 (Periodenverdopplung),
 *      energiekompensiert und klickfrei.
 *   4. Aspiration: stimmhaft-gegateter xorshift-Rauschanteil, 2-Pol-Butterworth
 *      HPF @ 2 kHz + 1-Pol-LPF @ 6.5 kHz (Luftband), mit Pre-Emphasis
 *      kompensiert und mit f0 moduliert; skaliert gegen mehrstimmigen
 *      Zischteppich (~N^-0.25).
 *
 * Alle Zustandsvariablen werden pro Block gesichert und auf Denormale/NaN
 * gesaeubert. Keine Allokation, kein Lock, kein Log.
 */

#include "pl_voice_char.h"
#include "pl_lpc.h"

#include <math.h>
#include <string.h>

#define PL_VC_PI ( 3.14159265358979323846 )

static inline float vc_clampf(float x, float lo, float hi)
{
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static inline float vc_smoothstepf(float edge0, float edge1, float x)
{
    float t = vc_clampf((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline float vc_midi_from_f0(float targetF0Hz)
{
    if (isfinite(targetF0Hz) && targetF0Hz > 20.0f && targetF0Hz < 4000.0f)
        return 69.0f + 12.0f * log2f(targetF0Hz / 440.0f);
    return 60.0f;
}

/* Einzige Wahrheit fuer den Glottis-Tilt-Zielwert (Audio + UI-Analyzer). */
static float vc_tilt_target_db(float effAmount01, float targetF0Hz,
                               float randTiltNorm)
{
    float midi, wLow, wHigh, rnd;

    if (!isfinite(effAmount01) || !(effAmount01 > 0.0f))
        return 0.0f;
    if (effAmount01 > 1.0f)
        effAmount01 = 1.0f;
    midi = vc_midi_from_f0(targetF0Hz);
    wLow  = 1.0f - vc_smoothstepf(43.0f, 54.0f, midi);
    wHigh = vc_smoothstepf(58.0f, 69.0f, midi);
    rnd = isfinite(randTiltNorm) ? vc_clampf(randTiltNorm, -1.0f, 1.0f)
                                 : 0.0f;
    return vc_clampf(
        effAmount01 * (wLow * 5.0f + wHigh * (-11.0f)) + rnd * 7.5f,
        -18.0f, 14.0f);
}

float pl_voice_char_tilt_db(float effAmount01, float targetF0Hz,
                            float randTiltNorm)
{
    return vc_tilt_target_db(effAmount01, targetF0Hz, randTiltNorm);
}

float pl_voice_char_tilt_mag_db(float tiltDb, float freqHz, double sampleRate)
{
    double sr, gTilt, K, a0, b0, b1, a1;
    double w, cs, sn, numR, numI, denR, denI, mag2;

    if (!isfinite(tiltDb) || !isfinite(freqHz))
        return 0.0f;
    sr = (sampleRate > 0.0 && isfinite(sampleRate)) ? sampleRate : 48000.0;
    if (freqHz < 0.0f)
        freqHz = -freqHz;
    if ((double)freqHz > 0.5 * sr)
        freqHz = (float)(0.5 * sr);
    gTilt = pow(10.0, (double)tiltDb / 40.0);
    K = tan(PL_VC_PI * 800.0 / sr);
    a0 = 1.0 + gTilt * K;
    b0 = (gTilt + K) / a0;
    b1 = (K - gTilt) / a0;
    a1 = (gTilt * K - 1.0) / a0;
    w = 2.0 * PL_VC_PI * (double)freqHz / sr;
    cs = cos(w);
    sn = sin(w);
    numR = b0 + b1 * cs;
    numI = -b1 * sn;
    denR = 1.0 + a1 * cs;
    denI = -a1 * sn;
    mag2 = (numR * numR + numI * numI)
         / (denR * denR + denI * denI + 1.0e-30);
    return (float)(10.0 * log10(mag2 + 1.0e-30));
}

float pl_voice_char_breath_gain(float effAmount01, float targetF0Hz,
                                int nActiveVoices, float randBreathAmt)
{
    float midi, wHigh, rnd, activeNorm;

    if (!isfinite(effAmount01) || !(effAmount01 > 0.0f))
        return 0.0f;
    if (effAmount01 > 1.0f)
        effAmount01 = 1.0f;
    midi = vc_midi_from_f0(targetF0Hz);
    wHigh = vc_smoothstepf(58.0f, 69.0f, midi);
    rnd = isfinite(randBreathAmt) ? vc_clampf(randBreathAmt, 0.0f, 1.0f)
                                  : 0.0f;
    activeNorm = powf((float)((nActiveVoices > 1) ? nActiveVoices : 1),
                      -0.25f);
    return vc_clampf(
        (effAmount01 * wHigh * 0.65f
         + rnd * (0.50f + 0.50f * wHigh)) * 0.58f * activeNorm,
        0.0f, 0.90f);
}

/* Denormale/NaN-Sicherung fuer gespeicherte Filter-/Huellzustaende. */
static inline float vc_clean(float s)
{
    if (!isfinite(s))
        return 0.0f;
    if (fabsf(s) < 1.0e-20f)
        return 0.0f;
    return s;
}

/* C3: Numerisch integrierte Luftband-RMS fuer weisses Rauschen der Varianz
 * 1/3 durch HP-Biquad, 1-Pol-LPF @ 6.5 kHz und Pre-Emphasis (1 - preA z^-1).
 * K = 256 Punkte ueber [0, pi]; reine Vorberechnungs-Mathematik. */
static float vc_compute_breath_rms(double sr, double preA,
                                   float hpB0, float hpB1, float hpB2,
                                   float hpA1, float hpA2)
{
    const int K = 256;
    double acc = 0.0;
    double lpCoef;
    int k;

    if (!(sr > 0.0) || !isfinite(sr))
        sr = 48000.0;
    lpCoef = 1.0 - exp(-2.0 * PL_VC_PI * 6500.0 / sr);
    for (k = 0; k < K; ++k) {
        const double w = PL_VC_PI * ((double)k + 0.5) / (double)K;
        const double c1 = cos(w), s1 = -sin(w);
        const double c2 = cos(2.0 * w), s2 = -sin(2.0 * w);
        double nR, nI, dR, dI, hpR, hpI;
        double hR, hI, m2;

        /* Zaehler HP-Biquad */
        nR = (double)hpB0 + (double)hpB1 * c1 + (double)hpB2 * c2;
        nI = (double)hpB1 * s1 + (double)hpB2 * s2;
        /* Nenner HP-Biquad */
        dR = 1.0 + (double)hpA1 * c1 + (double)hpA2 * c2;
        dI = (double)hpA1 * s1 + (double)hpA2 * s2;
        {
            const double den = dR * dR + dI * dI + 1.0e-30;
            hpR = (nR * dR + nI * dI) / den;
            hpI = (nI * dR - nR * dI) / den;
        }
        /* 1-Pol-LPF: c / (1 - (1-c) e^{-jw}) */
        {
            const double a = 1.0 - lpCoef;
            const double lR = 1.0 - a * c1;
            const double lI = -a * s1;
            const double den = lR * lR + lI * lI + 1.0e-30;
            hR = lpCoef * (hpR * lR + hpI * lI) / den;
            hI = lpCoef * (hpI * lR - hpR * lI) / den;
        }
        /* Pre-Emphasis: 1 - preA e^{-jw} */
        {
            const double pR = 1.0 - preA * c1;
            const double pI = -preA * s1;
            const double oR = hR * pR - hI * pI;
            const double oI = hR * pI + hI * pR;
            m2 = oR * oR + oI * oI;
        }
        acc += m2;
    }
    acc /= (double)K;
    acc *= (1.0 / 3.0);   /* Varianz der uniformen [-1,1]-Zufallszahl */
    return (float)sqrt(acc);
}

static inline float vc_xorshift_f32(uint32_t* st)
{
    uint32_t x = *st;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (x == 0u)
        x = 0x9E3779B9u;
    *st = x;
    /* [-1, +1] */
    return ((float)(x >> 8) * (1.0f / 8388608.0f)) - 1.0f;
}

void pl_voice_char_prepare(PL_VoiceChar* vc, int slot, double sampleRate)
{
    double sr;
    double w0, cs, sn, alpha, a0;

    if (vc == NULL)
        return;
    memset(vc, 0, sizeof(*vc));
    sr = (sampleRate > 0.0 && isfinite(sampleRate)) ? sampleRate : 48000.0;
    vc->slot     = slot & (PL_VOICE_CHAR_MAX_VOICES - 1);
    vc->sr       = sr;
    vc->preAlpha = pl_lpc_preemphasis_alpha(sr);
    vc->tiltK    = tan(PL_VC_PI * 800.0 / sr);
    vc->rmsCoef   = 1.0f - expf(-1.0f / (0.025f * (float)sr));
    vc->vAtkCoef  = 1.0f - expf(-1.0f / (0.012f * (float)sr));
    vc->vRelCoef  = 1.0f - expf(-1.0f / (0.020f * (float)sr));
    vc->satLpCoef = 1.0f - expf(-2.0f * (float)PL_VC_PI * 2500.0f
                                / (float)sr);
    vc->bpLpCoef  = 1.0f - expf(-2.0f * (float)PL_VC_PI * 6500.0f
                                / (float)sr);
    vc->rng      = 0x9E3779B9u
                 ^ (uint32_t)(vc->slot + 1) * 0x85EBCA6Bu;
    vc->f0Phase  = (double)vc->slot
                 * (2.0 / (double)PL_VOICE_CHAR_MAX_VOICES);

    /* 2-Pol Butterworth High-Pass @ 2000 Hz (Luftband-Unterkante) */
    w0 = 2.0 * PL_VC_PI * 2000.0 / sr;
    cs = cos(w0);
    sn = sin(w0);
    alpha = sn / sqrt(2.0);
    a0 = 1.0 + alpha;
    vc->hpB0 = (float)((1.0 + cs) * 0.5 / a0);
    vc->hpB1 = (float)(-(1.0 + cs) / a0);
    vc->hpB2 = (float)((1.0 + cs) * 0.5 / a0);
    vc->hpA1 = (float)((-2.0 * cs) / a0);
    vc->hpA2 = (float)((1.0 - alpha) / a0);

    /* C3: Luftband-Normierung. Bei 48 kHz exakt bit-identisch (1/0.45); bei
     * anderen Raten wird die geaenderte Weissrausch-Spektraldichte und
     * Pre-Emphasis gegen die 48-kHz-Referenz kompensiert. */
    if (fabs(sr - 48000.0) < 1.0) {
        vc->breathNorm = 1.0f / 0.45f;
    } else {
        const double pre48 = pl_lpc_preemphasis_alpha(48000.0);
        double w48 = 2.0 * PL_VC_PI * 2000.0 / 48000.0;
        double cs48 = cos(w48), sn48 = sin(w48);
        double al48 = sn48 / sqrt(2.0), a048 = 1.0 + al48;
        float b0 = (float)((1.0 + cs48) * 0.5 / a048);
        float b1 = (float)(-(1.0 + cs48) / a048);
        float b2 = (float)((1.0 + cs48) * 0.5 / a048);
        float a1 = (float)((-2.0 * cs48) / a048);
        float a2 = (float)((1.0 - al48) / a048);
        double rms48 = (double)vc_compute_breath_rms(48000.0, pre48,
                                                     b0, b1, b2, a1, a2);
        double rmsSr = (double)vc_compute_breath_rms(sr, vc->preAlpha,
                                                     vc->hpB0, vc->hpB1,
                                                     vc->hpB2, vc->hpA1,
                                                     vc->hpA2);
        double norm = (rmsSr > 1.0e-12)
                    ? (rms48 / rmsSr) * (1.0 / 0.45) : (1.0 / 0.45);
        if (norm < 0.5) norm = 0.5;
        if (norm > 12.0) norm = 12.0;
        vc->breathNorm = (float)norm;
    }
}

void pl_voice_char_reset(PL_VoiceChar* vc)
{
    int slot;
    double sr, preAlpha, tiltK;
    float hpB0, hpB1, hpB2, hpA1, hpA2, breathNorm;
    float rmsCoef, vAtkCoef, vRelCoef, satLpCoef, bpLpCoef;

    if (vc == NULL)
        return;
    /* Konfiguration/Stammdaten erhalten, nur Laufzustand loeschen. */
    slot = vc->slot;
    sr = vc->sr;
    preAlpha = vc->preAlpha;
    tiltK = vc->tiltK;
    hpB0 = vc->hpB0; hpB1 = vc->hpB1; hpB2 = vc->hpB2;
    hpA1 = vc->hpA1; hpA2 = vc->hpA2;
    breathNorm = vc->breathNorm;
    rmsCoef = vc->rmsCoef;
    vAtkCoef = vc->vAtkCoef;
    vRelCoef = vc->vRelCoef;
    satLpCoef = vc->satLpCoef;
    bpLpCoef = vc->bpLpCoef;

    memset(vc, 0, sizeof(*vc));
    vc->slot = slot;
    vc->sr = sr;
    vc->preAlpha = preAlpha;
    vc->tiltK = tiltK;
    vc->breathNorm = breathNorm;
    vc->rmsCoef = rmsCoef;
    vc->vAtkCoef = vAtkCoef;
    vc->vRelCoef = vRelCoef;
    vc->satLpCoef = satLpCoef;
    vc->bpLpCoef = bpLpCoef;
    vc->hpB0 = hpB0; vc->hpB1 = hpB1; vc->hpB2 = hpB2;
    vc->hpA1 = hpA1; vc->hpA2 = hpA2;
    vc->rng = 0x9E3779B9u
            ^ (uint32_t)(slot + 1) * 0x85EBCA6Bu;
    vc->f0Phase = (double)slot
                * (2.0 / (double)PL_VOICE_CHAR_MAX_VOICES);
}

void pl_voice_char_process(PL_VoiceChar* vc,
                           float* resid,
                           int nSamples,
                           float effAmount01,
                           float targetF0Hz,
                           int voiced,
                           int nActiveVoices,
                           float randTiltNorm,
                           float randBreathAmt,
                           float randGritAmt)
{
    float midi, wLow, wFry;
    float tiltTargetDb, gritAmt, fryDepthTarget;
    float breathGain;
    float rndTilt, rndBreath, rndGrit;
    float tiltCoef, tB0, tB1, tA1;
    double gTilt, K, a0;
    int doGrit, doBreath, doFry;
    float satDrive, satBias, satOff, sech2, satComp, satMix;
    float preA, vTgt;
    double phaseInc, ph;
    float tx1, ty1, hx1, hx2, hy1, hy2, bpLp, hpx1;
    float deSt, deRmsSq, satLp, rePx1, rmsSq, vEnv;
    uint32_t rng;
    int i;

    if (vc == NULL || resid == NULL || nSamples <= 0)
        return;
    if (!(effAmount01 > 1.0e-6f))
        return; /* exakter, bit-identischer Bypass */
    if (effAmount01 > 1.0f)
        effAmount01 = 1.0f;
    if (!isfinite(effAmount01))
        return;

    rndTilt   = isfinite(randTiltNorm) ? vc_clampf(randTiltNorm, -1.0f, 1.0f)
                                       : 0.0f;
    rndBreath = isfinite(randBreathAmt) ? vc_clampf(randBreathAmt, 0.0f, 1.0f)
                                        : 0.0f;
    rndGrit   = isfinite(randGritAmt) ? vc_clampf(randGritAmt, 0.0f, 1.0f)
                                      : 0.0f;

    /* 1. Register-Keytracking aus der Zieltonhoehe */
    midi = vc_midi_from_f0(targetF0Hz);

    /* Tief: voll unter G2 (43), sanft auslaufend bis F#3 (54) */
    wLow  = 1.0f - vc_smoothstepf(43.0f, 54.0f, midi);
    /* Knarren/Fry: G2..D3 (43..50), ~98..147 Hz */
    wFry  = 1.0f - vc_smoothstepf(43.0f, 50.0f, midi);

    /* Zielwerte pro Block */
    tiltTargetDb = vc_tilt_target_db(effAmount01, targetF0Hz, rndTilt);

    gritAmt = vc_clampf(
        effAmount01 * wLow * 0.65f + rndGrit * (0.55f + 0.45f * wLow),
        0.0f, 1.35f);

    fryDepthTarget = vc_clampf(
        wFry * (0.08f * effAmount01 + 0.10f * rndGrit),
        0.0f, 0.18f);

    /* Sanfte Anti-Zisch-Skalierung: die Stimmenmischung skaliert bereits
     * 1/sqrt(N); zusaetzliches N^-0.25 daempft den Gesamt-Hauch bei 16
     * Stimmen um ~3 dB, ohne ihn unhoerbar zu machen. Gemeinsame Formel mit
     * dem Phase Vocoder (pl_voice_char_breath_gain). */
    breathGain = pl_voice_char_breath_gain(effAmount01, targetF0Hz,
                                           nActiveVoices, rndBreath);

    /* Glottis-Tilt sanft nachfuehren (~20 ms) + Bilinear-Koeffizienten */
    tiltCoef = 1.0f - expf(-(float)nSamples / (0.020f * (float)vc->sr));
    vc->tiltDbCur += (tiltTargetDb - vc->tiltDbCur) * tiltCoef;
    if (!isfinite(vc->tiltDbCur))
        vc->tiltDbCur = 0.0f;
    gTilt = pow(10.0, (double)vc->tiltDbCur / 40.0);
    K = vc->tiltK;
    a0 = 1.0 + gTilt * K;
    tB0 = (float)((gTilt + K) / a0);
    tB1 = (float)((K - gTilt) / a0);
    tA1 = (float)((gTilt * K - 1.0) / a0);

    /* Saettigungsparameter fuer diesen Block (auf de-emphasiertem Glottis-Signal) */
    doGrit = (gritAmt > 1.0e-4f) ? 1 : 0;
    satDrive = 0.55f + 0.70f * gritAmt;
    satBias  = 0.28f * gritAmt;
    satOff   = doGrit ? tanhf(satDrive * satBias) : 0.0f;
    sech2    = 1.0f - satOff * satOff;
    satComp  = doGrit ? (1.0f / (satDrive * sech2 + 1.0e-5f)) : 1.0f;
    satMix   = vc_clampf(gritAmt * 0.55f, 0.0f, 0.65f);

    /* Zeitkonstanten Sample-weise (Audit D6: in prepare() vorberechnet). */
    const float rmsCoef   = vc->rmsCoef;
    const float vAtkCoef  = vc->vAtkCoef;
    const float vRelCoef  = vc->vRelCoef;
    const float satLpCoef = vc->satLpCoef;
    const float bpLpCoef  = vc->bpLpCoef;
    preA     = (float)vc->preAlpha;
    vTgt     = voiced ? 1.0f : 0.0f;
    phaseInc = (isfinite(targetF0Hz) && targetF0Hz > 30.0f
                && targetF0Hz < 2000.0f)
             ? ((double)targetF0Hz / vc->sr)
             : (120.0 / vc->sr);
    doBreath = (breathGain > 1.0e-5f) ? 1 : 0;
    doFry    = (fryDepthTarget > 1.0e-4f) ? 1 : 0;

    tx1 = vc->tiltX1; ty1 = vc->tiltY1;
    hx1 = vc->hpX1; hx2 = vc->hpX2; hy1 = vc->hpY1; hy2 = vc->hpY2;
    bpLp = vc->bpLpState;
    hpx1 = vc->hpPreX1;
    deSt = vc->deState;
    deRmsSq = vc->deRmsSqEnv;
    satLp = vc->satLpState;
    rePx1 = vc->rePreX1;
    rmsSq = vc->rmsSqEnv;
    vEnv  = vc->voicedEnv;
    ph    = vc->f0Phase;
    rng   = vc->rng;

    for (i = 0; i < nSamples; ++i) {
        float x = resid[i];
        float y, rms, vCoef;
        if (!isfinite(x))
            x = 0.0f;

        /* Residuum-RMS & Voiced-Gate fortschreiben */
        rmsSq += (x * x - rmsSq) * rmsCoef;
        if (!isfinite(rmsSq) || rmsSq < 0.0f)
            rmsSq = 0.0f;
        vCoef = (vTgt > vEnv) ? vAtkCoef : vRelCoef;
        vEnv += (vTgt - vEnv) * vCoef;
        if (vEnv < 0.0f) vEnv = 0.0f;
        if (vEnv > 1.0f) vEnv = 1.0f;
        rms = sqrtf(rmsSq + 1.0e-10f);

        /* Phase [0..2) fortschreiben */
        ph += phaseInc;
        if (ph >= 2.0)
            ph -= 2.0;
        else if (ph < 0.0)
            ph += 2.0;

        /* 1. Glottis-Tilt (1-Pol/1-Nullstelle, 0 dB @ 800 Hz) */
        y = tB0 * x + tB1 * tx1 - tA1 * ty1;
        tx1 = x;
        ty1 = y;

        /* 2. Bass-Grit: De-Emphasis -> asymmetrische tanh-Saettigung ->
         *    Re-Emphasis. Die kurze De-Emphasis laesst den echten Grundton
         *    die Saettigung treiben (warme 2./3. Obertoene, kein Sub-Mulm),
         *    die Re-Emphasis entfernt jeden Gleichanteil automatisch. */
        deSt = y + preA * deSt;
        if (!isfinite(deSt))
            deSt = 0.0f;
        deRmsSq += (deSt * deSt - deRmsSq) * rmsCoef;
        if (!isfinite(deRmsSq) || deRmsSq < 0.0f)
            deRmsSq = 0.0f;
        {
            float satDelta = 0.0f;
            if (doGrit && vEnv > 1.0e-4f) {
                const float deRms = sqrtf(deRmsSq + 1.0e-10f);
                const float invDe = 1.0f / (deRms + 1.0e-4f);
                const float u = vc_clampf(deSt * invDe, -6.0f, 6.0f);
                const float s = (tanhf(satDrive * (u + satBias)) - satOff)
                              * satComp;
                const float deSat = s * (deRms + 1.0e-4f);
                satDelta = deSat - deSt;
            }
            /* 1-Pol-Tiefpass (2.5 kHz) nur auf die hinzugefuegte
             * nichtlineare Differenz -> keine HF-Knackser nach Re-Emphasis. */
            satLp += (satDelta - satLp) * satLpCoef;
            if (!isfinite(satLp))
                satLp = 0.0f;
            if (doGrit && vEnv > 1.0e-4f) {
                const float deMix = deSt + (satMix * vEnv) * satLp;
                y = deMix - preA * rePx1;
                rePx1 = deMix;
            } else {
                rePx1 = deSt;
            }
        }

        /* 3. Bass-Knarren: Sub-Perioden-AM bei f0/2 (glatt, klickfrei,
         *    energiekompensiert). */
        if (doFry && vEnv > 1.0e-4f) {
            const float d = fryDepthTarget * vEnv;
            const float mod = 1.0f - d * 0.5f
                            * (1.0f - cosf((float)(PL_VC_PI * ph)));
            const float norm = 1.0f / (1.0f - 0.5f * d);
            y *= mod * norm;
        }

        /* 4. Aspiration/Hauch (hohe Stimmen, strikt voiced-gated,
         *    Pre-Emphasis-kompensiert). */
        if (doBreath && vEnv > 1.0e-4f && rms > 1.0e-5f) {
            const float w = vc_xorshift_f32(&rng);
            const float hp = vc->hpB0 * w + vc->hpB1 * hx1
                           + vc->hpB2 * hx2
                           - vc->hpA1 * hy1 - vc->hpA2 * hy2;
            float nPre, f0Mod;
            hx2 = hx1; hx1 = w;
            hy2 = hy1; hy1 = hp;
            /* Luftband: 1-Pol-LPF @ 6.5 kHz direkt nach dem HPF. */
            bpLp += (hp - bpLp) * bpLpCoef;
            if (!isfinite(bpLp))
                bpLp = 0.0f;
            /* Pre-Emphasis kompensiert die De-Emphasis am Ausgang von
             * pl_lpc_synthesize(). */
            nPre = bpLp - preA * hpx1;
            hpx1 = bpLp;
            /* Synchron zur Grundperiode f0 "atmen" */
            f0Mod = 0.78f + 0.22f * sinf((float)(2.0 * PL_VC_PI * ph));
            /* Normierung: RMS(nPre) ~ 0.45 im Luftband bei 48 kHz. */
            y += nPre * (rms * vc->breathNorm) * breathGain * vEnv * f0Mod;
        }

        if (!isfinite(y))
            y = 0.0f;
        resid[i] = y;
    }

    /* Zustand sichern und Denormale/NaN bereinigen. */
    vc->tiltX1 = vc_clean(tx1);
    vc->tiltY1 = vc_clean(ty1);
    vc->hpX1 = vc_clean(hx1);
    vc->hpX2 = vc_clean(hx2);
    vc->hpY1 = vc_clean(hy1);
    vc->hpY2 = vc_clean(hy2);
    vc->bpLpState = vc_clean(bpLp);
    vc->hpPreX1 = vc_clean(hpx1);
    vc->deState = vc_clean(deSt);
    vc->deRmsSqEnv = vc_clean(deRmsSq);
    vc->satLpState = vc_clean(satLp);
    vc->rePreX1 = vc_clean(rePx1);
    vc->rmsSqEnv = vc_clean(rmsSq);
    vc->voicedEnv = vc_clean(vEnv);
    vc->f0Phase = isfinite(ph) ? ph : 0.0;
    vc->rng = rng;
}

void pl_voice_char_process_post_audio(PL_VoiceChar* vc,
                                      float* audio,
                                      int nSamples,
                                      float effAmount01,
                                      float targetF0Hz,
                                      int voiced,
                                      float randGritAmt)
{
    float midi, wLow, wFry;
    float gritAmt, fryDepthTarget;
    float rndGrit;
    int doGrit, doFry;
    float satDrive, satBias, satOff, sech2, satComp, satMix;
    float rmsCoef, vAtkCoef, vRelCoef, satLpCoef, dcR;
    float satLp, dcX1, dcY1, rmsSq, vEnv, vTgt;
    double phaseInc, ph;
    int i;

    if (vc == NULL || audio == NULL || nSamples <= 0)
        return;
    if (!isfinite(effAmount01) || !(effAmount01 > 1.0e-6f))
        return; /* exakter, bit-identischer Bypass */
    if (effAmount01 > 1.0f)
        effAmount01 = 1.0f;

    rndGrit = isfinite(randGritAmt) ? vc_clampf(randGritAmt, 0.0f, 1.0f)
                                    : 0.0f;

    midi = vc_midi_from_f0(targetF0Hz);
    wLow = 1.0f - vc_smoothstepf(43.0f, 54.0f, midi);
    wFry = 1.0f - vc_smoothstepf(43.0f, 50.0f, midi);

    gritAmt = vc_clampf(
        effAmount01 * wLow * 0.65f + rndGrit * (0.55f + 0.45f * wLow),
        0.0f, 1.35f);
    fryDepthTarget = vc_clampf(
        wFry * (0.08f * effAmount01 + 0.10f * rndGrit),
        0.0f, 0.18f);

    doGrit = (gritAmt > 1.0e-4f) ? 1 : 0;
    doFry = (fryDepthTarget > 1.0e-4f) ? 1 : 0;
    if (!doGrit && !doFry)
        return;

    satDrive = 0.55f + 0.70f * gritAmt;
    satBias  = 0.28f * gritAmt;
    satOff   = doGrit ? tanhf(satDrive * satBias) : 0.0f;
    sech2    = 1.0f - satOff * satOff;
    satComp  = doGrit ? (1.0f / (satDrive * sech2 + 1.0e-5f)) : 1.0f;
    satMix   = vc_clampf(gritAmt * 0.55f, 0.0f, 0.65f);

    rmsCoef   = vc->rmsCoef;
    vAtkCoef  = vc->vAtkCoef;
    vRelCoef  = vc->vRelCoef;
    satLpCoef = vc->satLpCoef;
    dcR       = expf(-2.0f * (float)PL_VC_PI * 20.0f / (float)vc->sr);
    vTgt      = voiced ? 1.0f : 0.0f;
    phaseInc  = (isfinite(targetF0Hz) && targetF0Hz > 30.0f
                 && targetF0Hz < 2000.0f)
              ? ((double)targetF0Hz / vc->sr)
              : (120.0 / vc->sr);

    satLp = vc->satLpState;
    dcX1  = vc->dcX1;
    dcY1  = vc->dcY1;
    rmsSq = vc->rmsSqEnv;
    vEnv  = vc->voicedEnv;
    ph    = vc->f0Phase;

    for (i = 0; i < nSamples; ++i) {
        float x = audio[i];
        float y, rms, vCoef;

        if (!isfinite(x))
            x = 0.0f;

        rmsSq += (x * x - rmsSq) * rmsCoef;
        if (!isfinite(rmsSq) || rmsSq < 0.0f)
            rmsSq = 0.0f;
        vCoef = (vTgt > vEnv) ? vAtkCoef : vRelCoef;
        vEnv += (vTgt - vEnv) * vCoef;
        if (vEnv < 0.0f) vEnv = 0.0f;
        if (vEnv > 1.0f) vEnv = 1.0f;
        rms = sqrtf(rmsSq + 1.0e-10f);

        ph += phaseInc;
        if (ph >= 2.0)
            ph -= 2.0;
        else if (ph < 0.0)
            ph += 2.0;

        y = x;

        /* Bass-Grit: RMS-normiertes, asymmetrisches tanh direkt auf dem
         * de-emphasierten Audiosignal, danach 20-Hz-DC-Blocker und 2.5-kHz-
         * 1-Pol-LPF auf der nichtlinearen Differenz. */
        if (doGrit) {
            float satDelta = 0.0f;
            if (vEnv > 1.0e-4f) {
                const float invRms = 1.0f / (rms + 1.0e-4f);
                const float u = vc_clampf(x * invRms, -6.0f, 6.0f);
                const float s = (tanhf(satDrive * (u + satBias)) - satOff)
                              * satComp;
                const float deSat = s * (rms + 1.0e-4f);
                satDelta = deSat - x;
            }
            {
                const float dc = satDelta - dcX1 + dcR * dcY1;
                dcX1 = satDelta;
                dcY1 = dc;
                satLp += (dc - satLp) * satLpCoef;
            }
            if (!isfinite(satLp))
                satLp = 0.0f;
            if (vEnv > 1.0e-4f)
                y += (satMix * vEnv) * satLp;
        }

        /* Bass-Fry: energiekompensierte f0/2-AM, klickfrei. */
        if (doFry && vEnv > 1.0e-4f) {
            const float d = fryDepthTarget * vEnv;
            const float mod = 1.0f - d * 0.5f
                            * (1.0f - cosf((float)(PL_VC_PI * ph)));
            const float norm = 1.0f / (1.0f - 0.5f * d);
            y *= mod * norm;
        }

        if (!isfinite(y))
            y = 0.0f;
        audio[i] = y;
    }

    vc->satLpState = vc_clean(satLp);
    vc->dcX1 = vc_clean(dcX1);
    vc->dcY1 = vc_clean(dcY1);
    vc->rmsSqEnv = vc_clean(rmsSq);
    vc->voicedEnv = vc_clean(vEnv);
    vc->f0Phase = isfinite(ph) ? ph : 0.0;
}
