/*
 * PitchLab - Poly-Engine: LPC motor vtable, WSOLA resync & audio processing
 * (WP-121 Stage 2 split from monolithic pl_poly_engine.c).
 */

#include "pl_poly_engine_internal.h"

float pl_pe_sanitize(float v)
{
    if (!isfinite(v))
        return 0.0f;
    if (fabsf(v) < PL_POLY_DENORMAL_EPS)
        return 0.0f;
    return v;
}

/* Effektivwert eines Frames (Kanal 0). Nur fuer die Pegel-Vorbelegung der
 * Formant-Blende (Fix WP-72) - kein Sample-Pfad, keine Allokation. */
double pl_pe_frame_rms(const float* x, int n)
{
    double s = 0.0;
    int i;
    if (x == NULL || n <= 0)
        return 0.0;
    for (i = 0; i < n; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)n);
}

/* ------------------------------------------------------------------------- */
/*                    Gemeinsamer LPC-Motor-Zustandsautomat                  */
/* ------------------------------------------------------------------------- */

/* Die vier LPC-Motoren (PSOLA, PSYNC, WSOLA, MULTIRES) teilen sich denselben
 * Vorlauf-/Blend-/Remove-Gain-Zustandsautomaten. Nur die konkreten Motor-
 * Aufrufe unterscheiden sich; sie liegen in dieser kleinen Operations-Tabelle.
 * Ausfuehrungsreihenfolge und Arithmetik sind identisch zu den frueheren vier
 * Kopien (bit-identisch). */
typedef struct {
    void* directHandle;
    void* lpcHandle;
    void (*reset)(void* h, float frameF);
    void (*processDirect)(void* h, float period, float frameF,
                          const float* in, float* out);
    void (*processLpc)(void* h, float period, float frameF,
                       const float* resid, const float* refIn, float* out);
} PL_PolyMotorOps;

static void motor_reset_psola(void* h, float frameF)
{
    pl_psola_voice_reset((PL_PsolaVoice*)h);
    pl_psola_voice_reset_factor((PL_PsolaVoice*)h, frameF);
}

static void motor_direct_psola(void* h, float period, float frameF,
                               const float* in, float* out)
{
    const float* pin[1];
    float* pout[1];
    pin[0]  = in;
    pout[0] = out;
    pl_psola_voice_set_period((PL_PsolaVoice*)h, period);
    pl_psola_voice_set_factor((PL_PsolaVoice*)h, frameF);
    pl_psola_voice_process((PL_PsolaVoice*)h, pin, pout, 1,
                           PL_POLY_FRAME_SIZE);
}

static void motor_lpc_psola(void* h, float period, float frameF,
                            const float* resid, const float* refIn, float* out)
{
    const float* resPin[1];
    float* resPout[1];
    (void)refIn;
    resPin[0]  = resid;
    resPout[0] = out;
    pl_psola_voice_set_period((PL_PsolaVoice*)h, period);
    pl_psola_voice_set_factor((PL_PsolaVoice*)h, frameF);
    pl_psola_voice_process((PL_PsolaVoice*)h, resPin, resPout, 1,
                           PL_POLY_FRAME_SIZE);
}

static void motor_reset_psync(void* h, float frameF)
{
    pl_psync_reset((PL_Psync*)h);
    pl_psync_reset_factor((PL_Psync*)h, frameF);
}

static void motor_direct_psync(void* h, float period, float frameF,
                               const float* in, float* out)
{
    const float* pin[1];
    float* pout[1];
    pin[0]  = in;
    pout[0] = out;
    pl_psync_set_period((PL_Psync*)h, period);
    pl_psync_set_factor((PL_Psync*)h, frameF);
    pl_psync_process((PL_Psync*)h, pin, pout, 1, PL_POLY_FRAME_SIZE);
}

static void motor_lpc_psync(void* h, float period, float frameF,
                            const float* resid, const float* refIn, float* out)
{
    const float* resPin[1];
    float* resPout[1];
    (void)refIn;
    resPin[0]  = resid;
    resPout[0] = out;
    pl_psync_set_period((PL_Psync*)h, period);
    pl_psync_set_factor((PL_Psync*)h, frameF);
    pl_psync_process((PL_Psync*)h, resPin, resPout, 1, PL_POLY_FRAME_SIZE);
}

static void motor_reset_wsola(void* h, float frameF)
{
    pl_wsola_voice_reset((PL_WsolaVoice*)h);
    pl_wsola_voice_reset_factor((PL_WsolaVoice*)h, frameF);
}

static void motor_direct_wsola(void* h, float period, float frameF,
                               const float* in, float* out)
{
    const float* pin[1];
    float* pout[1];
    (void)period;
    pin[0]  = in;
    pout[0] = out;
    pl_wsola_voice_set_factor((PL_WsolaVoice*)h, frameF);
    pl_wsola_voice_process((PL_WsolaVoice*)h, pin, pout, 1,
                           PL_POLY_FRAME_SIZE);
}

static void motor_lpc_wsola(void* h, float period, float frameF,
                            const float* resid, const float* refIn, float* out)
{
    const float* resPin[1];
    float* resPout[1];
    (void)period;
    resPin[0]  = resid;
    resPout[0] = out;
    pl_wsola_voice_set_factor((PL_WsolaVoice*)h, frameF);
    pl_wsola_voice_process_with_ref((PL_WsolaVoice*)h, resPin, refIn,
                                    resPout, 1, PL_POLY_FRAME_SIZE);
}

static void motor_reset_multires(void* h, float frameF)
{
    pl_multires_voice_reset((PL_MultiresVoice*)h);
    pl_multires_voice_reset_factor((PL_MultiresVoice*)h, frameF);
}

static void motor_direct_multires(void* h, float period, float frameF,
                                  const float* in, float* out)
{
    const float* pin[1];
    float* pout[1];
    (void)period;
    pin[0]  = in;
    pout[0] = out;
    pl_multires_voice_set_factor((PL_MultiresVoice*)h, frameF);
    pl_multires_voice_process((PL_MultiresVoice*)h, pin, pout, 1,
                              PL_POLY_FRAME_SIZE);
}

static void motor_lpc_multires(void* h, float period, float frameF,
                               const float* resid, const float* refIn,
                               float* out)
{
    const float* resPin[1];
    float* resPout[1];
    (void)period;
    (void)refIn;
    resPin[0]  = resid;
    resPout[0] = out;
    pl_multires_voice_set_factor((PL_MultiresVoice*)h, frameF);
    pl_multires_voice_process((PL_MultiresVoice*)h, resPin, resPout, 1,
                              PL_POLY_FRAME_SIZE);
}

/* WP-112: WSOLA-Unison-Phasen-Resync. Helfer sind reichweiten-/allokationsfrei
 * und laufen nur beim WSOLA-Motor mit >= 2 Stimmen auf demselben Faktor. */
static int poly_wsola_resync_path_tag(const PL_PolyEngine* eng,
                                      const PL_Voice* vo)
{
    const int preserve = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(eng->formantMode);
    const int remove = (eng->formantMode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
    if ((preserve || remove) && vo->lpc != NULL && vo->wsolaLpc != NULL)
        return 1;
    if (vo->wsola != NULL)
        return 2;
    return 0;
}

static void poly_wsola_resync_reset_voice(PL_PolyEngine* eng, int v)
{
    eng->wsolaMatchFrames[v] = 0;
    eng->wsolaResyncLeader[v] = -1;
    eng->wsolaResyncPos[v] = 0;
}

static void poly_wsola_resync_prepare(PL_PolyEngine* eng, int v,
                                      int pathTag, PL_WsolaVoice* wv)
{
    const float fv = eng->frameFactor[v];
    int u = -1;
    int i;
    PL_Voice* voU;
    PL_WsolaVoice* wr;
    if (wv == NULL)
        return;
    for (i = 0; i < v; ++i) {
        if (!pl_voice_pool_voice_needs_process(eng->pool, i))
            continue;
        if (eng->wsolaLeaderValid[i] != pathTag)
            continue;
        if (fabsf(fv - eng->frameFactor[i]) < 1.0e-5f) {
            u = i;
            break;
        }
    }
    if (u < 0) {
        poly_wsola_resync_reset_voice(eng, v);
        return;
    }
    if (eng->wsolaResyncLeader[v] != u) {
        voU = pl_voice_pool_get_voice(eng->pool, u);
        if (voU == NULL)
            return;
        wr = (pathTag == 1) ? voU->wsolaLpc : voU->wsola;
        if (wr == NULL)
            return;
        /* Cancel any stale crossfade if the leader changed. */
        eng->wsolaResyncPos[v] = 0;
        if (pl_wsola_voice_phase_differs(wv, wr)) {
            eng->wsolaMatchFrames[v]++;
            if (eng->wsolaMatchFrames[v]
                >= eng->wsolaResyncMatchFrames) {
                eng->wsolaResyncLeader[v] = u;
                eng->wsolaResyncPos[v] = 0;
            }
        } else {
            eng->wsolaMatchFrames[v] = 0;
        }
    }
}

static void poly_wsola_resync_save_apply(PL_PolyEngine* eng, int v,
                                         float* buf, int pathTag)
{
    int u, j;
    if (v < 0 || v >= PL_MAX_VOICES || buf == NULL)
        return;
    memcpy(eng->wsolaLeaderBuf[v], buf,
           (size_t)PL_POLY_FRAME_SIZE * sizeof(float));
    eng->wsolaLeaderValid[v] = pathTag;
    u = eng->wsolaResyncLeader[v];
    if (u < 0 || u >= v || u >= PL_MAX_VOICES)
        return;
    for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
        const int rp = eng->wsolaResyncPos[v];
        const float ph = (rp < eng->wsolaResyncSamples)
            ? ((float)rp / (float)eng->wsolaResyncSamples) : 1.0f;
        const float w = 0.5f - 0.5f
            * cosf(3.14159265358979323846f * ph);
        buf[j] = (1.0f - w) * buf[j] + w * eng->wsolaLeaderBuf[u][j];
        if (eng->wsolaResyncPos[v] < eng->wsolaResyncSamples)
            eng->wsolaResyncPos[v]++;
    }
    if (eng->wsolaResyncPos[v] >= eng->wsolaResyncSamples) {
        PL_Voice* voV = pl_voice_pool_get_voice(eng->pool, v);
        PL_Voice* voU = pl_voice_pool_get_voice(eng->pool, u);
        PL_WsolaVoice* wv = NULL;
        PL_WsolaVoice* wr = NULL;
        if (voV != NULL)
            wv = (pathTag == 1) ? voV->wsolaLpc : voV->wsola;
        if (voU != NULL)
            wr = (pathTag == 1) ? voU->wsolaLpc : voU->wsola;
        if (wv != NULL && wr != NULL)
            pl_wsola_voice_copy_phase_from(wv, wr);
        eng->wsolaResyncLeader[v] = -1;
        eng->wsolaResyncPos[v] = 0;
        eng->wsolaMatchFrames[v] = 0;
    }
}

/* Nach dem WSOLA-Frame: erst vergleichen/zaehlen (beide Stimmen haben den
 * aktuellen Frame jetzt verarbeitet), dann Leaderpuffer sichern und ggf.
 * ueberblenden. */
static void poly_wsola_resync_after_output(PL_PolyEngine* eng, int v,
                                           PL_Voice* vo, int pathTag,
                                           float* buf)
{
    PL_WsolaVoice* wv = (pathTag == 1) ? vo->wsolaLpc : vo->wsola;
    poly_wsola_resync_prepare(eng, v, pathTag, wv);
    poly_wsola_resync_save_apply(eng, v, buf, pathTag);
}

static void poly_process_voice_lpc_motor(PL_PolyEngine* eng, PL_Voice* vo,
                                         const PL_PolyMotorOps* ops,
                                         const float* vIn, float frameF,
                                         float period, int voiceIdx,
                                         int nActiveVoices)
{
    int wsolaTag = 0;
    if (eng->motor == PL_VOICE_MOTOR_WSOLA
        && voiceIdx >= 0 && voiceIdx < PL_MAX_VOICES)
        wsolaTag = poly_wsola_resync_path_tag(eng, vo);
    if (vo->lpc != NULL && ops->lpcHandle != NULL) {
        const float* lpcIn[1];
        float* resid[1];
        const float* synIn[1];
        float* synOut[1];
        const float* blendSrc[1];
        int lpcReady, anyLess, wantPreserve, modePreserve, lpcRun, j;
        int warmDone = 0;   /* Vorlauf endet in DIESEM Frame */
        int needLpc, modeRemove, modeActive, directRun;
        float btgt, bstep, b, gain, dirRms;
        float bramp[PL_POLY_FRAME_SIZE];

        /* 1. Modus & LPC-Analyse zuerst, damit klar ist, ob der Direktpfad
         * noch gebraucht wird. */
        modePreserve = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(eng->formantMode);
        modeRemove = (eng->formantMode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
        modeActive = modePreserve || modeRemove;
        if (modeActive)
            vo->lastActiveFormant = eng->formantMode;
        needLpc = modeActive
                  || (vo->formantWarm != 0)
                  || (vo->formantBlend < 1.0f);
        lpcReady = 0;
        if (needLpc) {
            lpcIn[0] = vIn;
            resid[0] = vo->lpcResid[0];
            /* WP-111/H2: WSOLA-Gruppenlaufzeit ist faktorabhaengig; der
             * Koeffizienten-Zeitbezug folgt dem effektiven Delay. Bei
             * frameF <= 1.02 identisch zur Nominal-Latenz. */
            if (eng->motor == PL_VOICE_MOTOR_WSOLA) {
                pl_lpc_set_delay((PL_Lpc*)vo->lpc,
                    pl_wsola_effective_delay(eng->sampleRate,
                                             (double)frameF));
            }
            pl_lpc_set_factor((PL_Lpc*)vo->lpc, (double)frameF);
            pl_lpc_set_nn_voiced(
                (PL_Lpc*)vo->lpc,
                (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0);
            pl_lpc_set_tracking_f0(
                (PL_Lpc*)vo->lpc,
                (eng->detVoiced && eng->detF0 > 0.0f)
                    ? (double)eng->detF0 * (double)frameF
                    : 0.0);
            pl_lpc_analyze((PL_Lpc*)vo->lpc, lpcIn, resid, 1,
                           PL_POLY_FRAME_SIZE);
            lpcReady = pl_lpc_window_full((PL_Lpc*)vo->lpc);
        }
        wantPreserve = modeActive && lpcReady;

        /* 2. Direktpfad nur rechnen, wenn aktiv oder waehrend Vorlauf/Blende
         * (im eingeschwungenen Formant-Modus pausiert er). */
        directRun = (!modeActive) || (!wantPreserve)
                    || (vo->formantBlend > 0.0f)
                    || (vo->formantWarm > 0)
                    || (vo->directWarm > 0);
        if (directRun) {
            if (!vo->directWasRun && vo->directHasRun) {
                ops->reset(ops->directHandle, frameF);
                vo->directWarm = pl_pe_motor_delay(eng);
            }
            vo->directHasRun = 1;
            ops->processDirect(ops->directHandle, period, frameF, vIn,
                               eng->voiceFrame[0]);
            if (wsolaTag == 2)
                poly_wsola_resync_after_output(eng, voiceIdx, vo, 2,
                                               eng->voiceFrame[0]);
        }
        vo->directWasRun = directRun;

        /* 3. Zustandsmaschine LPC-Pfad / Direkt-Vorlauf */
        if (!modeActive) {
            if (vo->formantBlend >= 1.0f)
                vo->formantWarm = 0;
        } else if (vo->formantWarm == 0
                   && vo->formantBlend >= 1.0f) {
            vo->formantWarm = (int)(PL_POLY_FORMANT_WARM_MS
                                    * 0.001 * eng->sampleRate);
            vo->warmInRms = 0.0f;
            vo->warmPathRms = 0.0f;
        }
        if (vo->directWarm > 0) {
            btgt = 0.0f;             /* Direktpfad waermt vor */
            vo->directWarm -= PL_POLY_FRAME_SIZE;
            if (vo->directWarm < 0)
                vo->directWarm = 0;
        } else if (vo->formantWarm > 0) {
            btgt = 1.0f;             /* noch Direktpfad */
            vo->formantWarm -= PL_POLY_FRAME_SIZE;
            if (vo->formantWarm <= 0) {
                vo->formantWarm = -1; /* Vorlauf fertig */
                warmDone = 1;
            }
        } else if (vo->formantWarm < 0) {
            btgt = wantPreserve ? 0.0f : 1.0f; /* einblenden */
        } else {
            btgt = 1.0f;             /* ruht: Direktpfad */
        }

        /* 4. Blende je Sample (0 = LPC, 1 = Direktpfad). */
        bstep = (float)(1.0 / (PL_POLY_FORMANT_BLEND_MS
                               * 0.001 * eng->sampleRate));
        anyLess = 0;
        b = vo->formantBlend;
        for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
            if (b < btgt) {
                b += bstep;
                if (b > btgt) b = btgt;
            } else if (b > btgt) {
                b -= bstep;
                if (b < btgt) b = btgt;
            }
            bramp[j] = b;
            if (b < 1.0f)
                anyLess = 1;
        }
        vo->formantBlend = bramp[PL_POLY_FRAME_SIZE - 1];

        /* 5. LPC-Seite. */
        lpcRun = anyLess || (vo->formantWarm > 0) || modeActive;
        if (lpcRun && !vo->lpcWasRun && vo->lpcHasRun) {
            ops->reset(ops->lpcHandle, frameF);
        }
        vo->lpcWasRun = lpcRun;
        if (lpcRun) {
            vo->lpcHasRun = 1;
            ops->processLpc(ops->lpcHandle, period, frameF,
                            vo->lpcResid[0], vIn, vo->lpcOut[0]);
            if (wsolaTag == 1)
                poly_wsola_resync_after_output(eng, voiceIdx, vo, 1,
                                               vo->lpcOut[0]);
            if (anyLess || vo->formantWarm > 0 || warmDone) {
                /* WP-110: Voice Character wirkt in Formant Preserve und Flat
                 * (Remove) auf dem gepitchten Residuum, VOR der
                 * Vokaltrakt-Filterung. Bei 0 % oder Formant = Off bleibt der
                 * Pfad bit-identisch unberuehrt. */
                {
                    const float humAmt =
                        PL_ATOMIC_LOAD_RLX(&eng->humAmount);
                    const float vcPct =
                        PL_ATOMIC_LOAD_RLX(&eng->humVoiceCharPct);
                    const float effVc = humAmt * (vcPct * 0.01f);
                    const int vcSlotOk =
                        (voiceIdx >= 0 && voiceIdx < PL_MAX_VOICES);
                    const int vcModeActive = modePreserve || modeRemove;
                    const int vcActive =
                        (effVc > 1.0e-5f && vcSlotOk && vcModeActive) ? 1 : 0;
                    if (vcSlotOk) {
                        if (vcActive) {
                            if (!eng->voiceCharWasActive[voiceIdx])
                                pl_voice_char_reset(
                                    &eng->voiceChar[voiceIdx]);
                            float targetF0 = 220.0f * frameF;
                            if (eng->detVoiced && eng->detF0 > 20.0f) {
                                targetF0 = eng->detF0 * frameF;
                            } else if (vo->note >= 0 && vo->note <= 127) {
                                targetF0 = 440.0f * powf(2.0f,
                                    ((float)vo->note - 69.0f) / 12.0f);
                            }
                            const int vcVoiced =
                                (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0;
                            PL_HumanizeChar hc = { 0.0f, 0.0f, 0.0f };
                            if (eng->humanize != NULL) {
                                pl_humanize_voice_char(eng->humanize,
                                                       voiceIdx, &hc);
                            }
                            pl_voice_char_process(
                                &eng->voiceChar[voiceIdx],
                                vo->lpcOut[0], PL_POLY_FRAME_SIZE,
                                effVc, targetF0, vcVoiced,
                                nActiveVoices,
                                hc.tiltNorm, hc.breathAmt, hc.gritAmt);
                            eng->voiceCharWasActive[voiceIdx] = 1;
                        } else if (eng->voiceCharWasActive[voiceIdx]) {
                            pl_voice_char_reset(&eng->voiceChar[voiceIdx]);
                            eng->voiceCharWasActive[voiceIdx] = 0;
                        }
                    }
                }
                const int usePreserve = modePreserve
                    || (!modeActive
                        && SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(
                            vo->lastActiveFormant));
                const int useRemove = modeRemove
                    || (!modeActive
                        && vo->lastActiveFormant
                               == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
                if (usePreserve) {
                    synIn[0]  = vo->lpcOut[0];
                    synOut[0] = vo->lpcResid[0];
                    pl_lpc_synthesize((PL_Lpc*)vo->lpc, synIn, synOut, 1,
                                      PL_POLY_FRAME_SIZE);
                    blendSrc[0] = vo->lpcResid[0];
                } else {
                    /* "entfernen": P(e) ohne Forward-Filter. */
                    blendSrc[0] = vo->lpcOut[0];
                }
                /* Pegel mit dem im Vorlauf gemessenen Verhaeltnis anheben,
                 * damit "entfernen" nicht leise wird. */
                gain = 1.0f;
                dirRms = 0.0f;
                if (useRemove) {
                    if (vo->removeGain <= 0.0f
                        && vo->warmPathRms > 1.0e-9f)
                        vo->removeGain = vo->warmInRms / vo->warmPathRms;
                    dirRms = (float)pl_pe_frame_rms(
                        directRun ? eng->voiceFrame[0] : vIn,
                        PL_POLY_FRAME_SIZE);
                    gain = vo->removeGain;
                    if (gain < 1.0f) gain = 1.0f;
                    if (gain > 1024.0f) gain = 1024.0f;
                }
                if (lpcReady && (vo->formantWarm > 0 || warmDone)) {
                    const float dRms = (float)pl_pe_frame_rms(
                        directRun ? eng->voiceFrame[0] : vIn,
                        PL_POLY_FRAME_SIZE);
                    const float pRms = (float)pl_pe_frame_rms(
                        blendSrc[0], PL_POLY_FRAME_SIZE);
                    if (vo->warmInRms <= 0.0f) {
                        vo->warmInRms = dRms;
                        vo->warmPathRms = pRms;
                    } else {
                        vo->warmInRms += 0.16f * (dRms - vo->warmInRms);
                        vo->warmPathRms += 0.16f * (pRms - vo->warmPathRms);
                    }
                }
                /* Ausgabe ueberblenden: b=1 Direkt, b=0 LPC. */
                if (!directRun) {
                    for (j = 0; j < PL_POLY_FRAME_SIZE; ++j)
                        eng->voiceFrame[0][j] = gain * blendSrc[0][j];
                } else {
                    for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                        const float bj = bramp[j];
                        eng->voiceFrame[0][j] =
                            bj * eng->voiceFrame[0][j]
                            + (1.0f - bj) * gain * blendSrc[0][j];
                    }
                }
                if (useRemove && dirRms > 1.0e-9f) {
                    const float oR = (float)pl_pe_frame_rms(
                        eng->voiceFrame[0], PL_POLY_FRAME_SIZE);
                    if (oR > 1.0e-9f) {
                        float corr = dirRms / oR;
                        if (corr < 0.9f) corr = 0.9f;
                        if (corr > 1.1f) corr = 1.1f;
                        vo->removeGain *= corr;
                        if (vo->removeGain < 1.0f)
                            vo->removeGain = 1.0f;
                        if (vo->removeGain > 1024.0f)
                            vo->removeGain = 1024.0f;
                    }
                }
            }
        }
        return;
    }

    /* Kein LPC-Pfad vorhanden: reiner Direktpfad. */
    vo->directHasRun = 1;
    vo->directWasRun = 1;
    ops->processDirect(ops->directHandle, period, frameF, vIn,
                       eng->voiceFrame[0]);
    if (wsolaTag == 2)
        poly_wsola_resync_after_output(eng, voiceIdx, vo, 2,
                                       eng->voiceFrame[0]);
}

/* --- Stage-1-Helfer: Blockvorbereitung, Zaehler, Humanize, Tracking ----- */

static int poly_prepare_block_swell(PL_PolyEngine* eng, double* duckStep,
                                    double* riseStep, int* pluckHold)
{
    const float swellMs = PL_ATOMIC_LOAD_RLX(&eng->wetAttackSwellMs);
    const int detDriven = PL_ATOMIC_LOAD_RLX(&eng->detectorDriven);
    if (!(swellMs > 0.0f) || !detDriven || !(eng->sampleRate > 0.0)) {
        eng->swellPos = 1.0;
        eng->swellPluckLeft = 0;
        eng->swellFlushLeft = 0;
        eng->swellGotOnset = 0;
        eng->swellInFast = 0.0;
        eng->swellInSlow = 0.0;
        return 0;
    }
    *duckStep = 1.0 / (0.004 * eng->sampleRate);
    *riseStep = 1.0 / ((double)swellMs * 0.001 * eng->sampleRate);
    if (!isfinite(*riseStep) || *riseStep <= 0.0)
        *riseStep = 1.0;
    *pluckHold = (int)(0.030 * eng->sampleRate);
    if (*pluckHold < 1)
        *pluckHold = 1;
    return 1;
}

static void poly_update_block_counters(PL_PolyEngine* eng, int nV)
{
    int v;
    (void)v;
    {
        int primeAny = 0;
        for (v = 0; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            if (pl_voice_pool_voice_needs_process(eng->pool, v)) {
                PL_ATOMIC_ADD_RLX(&eng->ctrProcessed, 1ull);
                if (vo != NULL && vo->state == PL_VOICE_PRIMING)
                    primeAny = 1;
            } else {
                PL_ATOMIC_ADD_RLX(&eng->ctrSkipped, 1ull);
            }
        }
        if (primeAny)
            PL_ATOMIC_ADD_RLX(&eng->ctrPrimeBlocks, 1ull);
    }
}

static int poly_step_block_humanize(PL_PolyEngine* eng, int nV,
                                    int nSamples)
{
    int v;
    int humActive = 0;
    (void)v;
    if (eng->humanize != NULL) {
        PL_HumanizeParams hp;
        hp.amount      = PL_ATOMIC_LOAD_RLX(&eng->humAmount);
        hp.timingMs    = PL_ATOMIC_LOAD_RLX(&eng->humTimingMs);
        hp.detuneCents = PL_ATOMIC_LOAD_RLX(&eng->humDetuneCents);
        hp.scoop       = PL_ATOMIC_LOAD_RLX(&eng->humScoop);
        hp.dynamics    = PL_ATOMIC_LOAD_RLX(&eng->humDynamics);
        hp.formantSpreadPct =
            PL_ATOMIC_LOAD_RLX(&eng->humFormantSpreadPct);
        hp.retriggerMs = PL_ATOMIC_LOAD_RLX(&eng->humRetriggerMs);
        hp.voiceCharacterPct = PL_ATOMIC_LOAD_RLX(&eng->humVoiceCharPct);
        pl_humanize_set_params(eng->humanize, &hp);
        /* C6: auch nach amount -> 0 aktiv bleiben, solange eine Stimme
         * klickfrei ausblendet (25-ms-Rampe). Kalter Bypass bleibt exakt 0. */
        humActive = (hp.amount > 1.0e-6f
                     || pl_humanize_has_active_voice(eng->humanize)) ? 1 : 0;
        /* WP-99c: Universal Attack Retrigger. `eng->detVoiced` laeuft in allen
         * sieben Pitch-Modi bereits mit 0 ms Extra-Latenz. Nach einer
         * stimmlosen Pause >= retriggerMs loest der naechste stimmhafte Block
         * fuer alle aktiven Stimmen einen frischen Onset-Scoop, Drift,
         * Formant-Jitter und Timing-Crossfade aus - VOR dem Tick, damit die
         * Modulation ab Sample 0 des Attacks wirkt. 0 ms = exakter Bypass. */
        {
            const float retrigMs =
                PL_ATOMIC_LOAD_RLX(&eng->humRetriggerMs);
            if (humActive && retrigMs > 0.5f && eng->sampleRate > 0.0
                && nSamples > 0) {
                const float blkMs = (float)((double)nSamples * 1000.0
                                            / eng->sampleRate);
                const int voicedNow = (eng->detVoiced != 0) ? 1 : 0;
                if (!voicedNow) {
                    eng->humUnvoicedMs += blkMs;
                    if (eng->humUnvoicedMs > 1000.0f)
                        eng->humUnvoicedMs = 1000.0f;
                } else {
                    if (!eng->humWasVoiced
                        && eng->humUnvoicedMs >= retrigMs) {
                        int hv;
                        for (hv = 0;
                             hv < nV && hv < PL_HUMANIZE_MAX_VOICES; ++hv) {
                            if (pl_voice_pool_voice_needs_process(eng->pool,
                                                                  hv))
                                pl_humanize_trigger_voice(eng->humanize, hv);
                        }
                    }
                    eng->humUnvoicedMs = 0.0f;
                }
                eng->humWasVoiced = voicedNow;
            } else {
                eng->humUnvoicedMs = 0.0f;
                eng->humWasVoiced = (eng->detVoiced != 0) ? 1 : 0;
            }
        }
        if (humActive) {
            uint16_t mask = 0u;
            for (v = 0; v < nV && v < PL_HUMANIZE_MAX_VOICES; ++v) {
                if (pl_voice_pool_voice_needs_process(eng->pool, v))
                    mask |= (uint16_t)(1u << v);
            }
            pl_humanize_tick_frame(eng->humanize, nSamples, mask);
        }
    }
    return humActive;
}

static void poly_track_voice_factors(PL_PolyEngine* eng, int nV)
{
    int v;
    (void)v;
    {
        const int detOk = eng->detVoiced
            || (PL_ATOMIC_LOAD_RLX(&eng->refMode) == PL_POLY_REF_FIXED_A4);
        /* WP-100b: erst ab dem zweiten stimmhaften Block (prevDetF0 > 0) und
         * nur bei relevanter Aenderung (> 0,5 ct, skaleninvariant: 0.00029
         * relativ). Die 1e-5-Schwelle aus dem Plan feuerte auf Detektor-
         * Rundungsrauschen und erzeugte Motor-Reset-Dips (staccato S2b).
         * Beim ersten Ansatz uebernimmt attackSnap; in offline_render ist
         * detF0 konstant -> detF0Changed bleibt 0, Referenz bit-identisch. */
        const int detF0Changed = (eng->detVoiced && eng->detF0 > 0.0f
            && isfinite(eng->detF0)
            && eng->prevDetF0 > 0.0f
            && fabsf(eng->detF0 - eng->prevDetF0)
                   > 0.00029f * eng->prevDetF0) ? 1 : 0;
        const float snapPeriod = (eng->periodSnap && eng->detVoiced
                                  && eng->detF0 > 0.0f)
            ? (float)(eng->sampleRate / (double)eng->detF0) : 0.0f;
        for (v = 0; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            if (vo == NULL)
                continue;
            if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING
                || vo->state == PL_VOICE_PRIMING) {
                int vibActive = 0;
                const float humSemis =
                    pl_humanize_voice_semis(eng->humanize, v);
                (void)pl_pe_voice_vib_semis(eng, v, vo, &vibActive);
                const int exprTuneActive =
                    (vo->exprTuneTarget != 0.0f || vo->exprTuneCur != 0.0f) ? 1 : 0;
                const int modActive =
                    (vibActive != 0) || (humSemis != 0.0f) || (exprTuneActive != 0);
                const int glideActive = (vo->glideCurMidi >= 0.0f);
                const int detMidi = pl_pe_is_det_midi_voice(eng, vo);
                /* WP-99b: Bei aktivem Glide/Modulationspfad ist `tgt` der
                 * STRIKT unmodulierte Basis-Faktor. Vibrato und Humanizer
                 * (Pitch Drift, Onset Scoop) setzt pl_pe_update_frame_factors()
                 * danach exakt einmal auf; Glide daempft sie nie. Ohne
                 * Modulation ist der Wert bit-identisch zum Altpfad. */
                const float tgt = (glideActive || modActive)
                    ? pl_pe_voice_base_target_factor_v(eng, vo)
                    : pl_pe_voice_target_factor_v(eng, v, vo, NULL);

                if (snapPeriod > 0.0f)
                    pl_voice_pool_snap_voice_period(eng->pool, v, snapPeriod);

                if (!vo->factorOverrideValid && !detOk) {
                    /* WP-100b: stimmlose Pause. Faktor, Startfaktor und
                     * Glide-Lage bleiben unangetastet; der letzte gueltige
                     * Stand wird gehalten statt auf 1.0 zu driften. */
                    if (vo->state == PL_VOICE_PRIMING)
                        vo->appliedFactor = 0.0f;
                    else if (glideActive || modActive)
                        vo->appliedFactor =
                            pl_pe_voice_effective_factor_now(eng, v, vo);
                    else
                        vo->appliedFactor =
                            pl_voice_pool_get_smoothed_factor(eng->pool, v);
                    continue;
                }

                if (glideActive) {
                    /* WP-92 (Follow-up): Die eigentliche Portamento-Glaettung
                     * laeuft EINMAL pro Frame in pl_pe_update_frame_factors();
                     * hier wird nur das unmodulierte Noten-Ziel nachgefuehrt.
                     * Kein Snap durch attackSnap/Humanize/Vibrato - das
                     * wuerde den Glide toeten. WP-100b: Beim Ansatz bleibt
                     * die MIDI-Glide-Position erhalten, nur die Basis wird
                     * sofort auf die aktuelle detF0 gezogen. */
                    vo->factor = tgt;
                    if (eng->attackSnap)
                        vo->glideCurFactor = pl_pe_note_factor_float_ex(
                            eng, (double)vo->glideCurMidi, 0.0f);
                } else if (modActive) {
                    /* WP-100b: Live-Kompensation und Ansatz snappen sofort;
                     * das MIDI-Portamento selbst laeuft ueber glideCurMidi. */
                    vo->factor = tgt;
                    if (eng->attackSnap || (detMidi && detF0Changed)) {
                        /* CRITICAL: startFactor mitziehen, sonst snappt das
                         * Priming-Ende im Pool zurueck auf 1.0. */
                        vo->startFactor = tgt;
                        vo->glideCurFactor = tgt;
                        if (vo->state != PL_VOICE_PRIMING)
                            pl_voice_pool_snap_dsp_factor(
                                eng->pool, v,
                                pl_pe_voice_effective_factor_now(eng, v, vo));
                    }
                } else if (eng->attackSnap || (detMidi && detF0Changed)) {
                    /* Attack oder relevante detF0-Aenderung: Faktor SOFORT
                     * setzen (Snap). `Glide` bleibt reines Noten-Portamento. */
                    pl_voice_pool_snap_voice_factor(eng->pool, v, tgt);
                } else if (vo->factorOverrideValid || detOk) {
                    /* Ein gueltiger externer Override wird unabhaengig von der
                     * Detection nachgezogen (REFERENCE haelt selbst den letzten
                     * Wert); ohne Override gilt unveraendert die alte Bedingung
                     * detOk -> bit-identisches Neutralverhalten. */
                    pl_voice_pool_set_voice_factor(eng->pool, v, tgt);
                    vo->glideCurFactor = vo->factor;
                }

                /* Paket I.4: Telemetrie-Spiegel des live an die Engine
                 * gegebenen Faktors. Priming meldet 0; bei Glide/Modulation
                 * liegt der exakte Frame-Wert vor, sonst der Motor-Ist-Wert
                 * (nicht mehr das gesprungene Ziel). */
                if (vo->state == PL_VOICE_PRIMING)
                    vo->appliedFactor = 0.0f;
                else if (glideActive || modActive)
                    vo->appliedFactor =
                        pl_pe_voice_effective_factor_now(eng, v, vo);
                else
                    vo->appliedFactor =
                        pl_voice_pool_get_smoothed_factor(eng->pool, v);
            } else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0) {
                vo->pendingFactor = pl_pe_voice_target_factor_note_v(eng, v, vo,
                                                               vo->pendingNote,
                                                               NULL);
                vo->appliedFactor = 0.0f;
            } else {
                vo->appliedFactor = 0.0f;
            }
        }
        /* WP-100b: Basis fuer den Block-Vergleich merken. Nur gueltige,
         * stimmhafte Werte; in Pausen bleibt der letzte stimmhafte Block
         * stehen (der Ansatz danach uebernimmt attackSnap). Ein bedingtes
         * Nachfuehren erst beim Snap wurde gemessen und verworfen: auf einem
         * steady Ton sammelt sich Detektor-Drift an und periodische
         * Motor-Resets erzeugen Dips (staccato S1/S2b). */
        if (eng->detVoiced && eng->detF0 > 0.0f && isfinite(eng->detF0))
            eng->prevDetF0 = eng->detF0;
        if (eng->attackSnap)
            eng->attackSnap = 0;
        if (eng->periodSnap)
            eng->periodSnap = 0;
    }
}

/* --- Stage-1-Helfer: Sample-AGC/Swell und Frame-Verarbeitung ------------- */

/* WP-112: Prueft, ob alle aktiven Stimmen aktuell denselben Pitch-Faktor
 * teilen (Unison). Fuer den Kaltstart-Zweig der Transienten-Pegelnachfuehrung:
 * nur dort ist die 1/sqrt(N)-Annahme gerechtfertigt; Akkorde mit bewusst
 * verschiedenen Faktoren behalten im Transienten-only-Kaltstart Unity. */
static int poly_active_factors_uniform(const PL_PolyEngine* eng)
{
    float f0 = 0.0f;
    int seen = 0;
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (!pl_voice_pool_voice_needs_process(eng->pool, v))
            continue;
        if (!seen) {
            f0 = eng->frameFactor[v];
            seen = 1;
        } else if (fabsf(eng->frameFactor[v] - f0) >= 1.0e-5f) {
            return 0;
        }
    }
    return 1;
}

static void poly_mix_sample_agc_swell(PL_PolyEngine* eng, int nCh, float* wet,
                                      const float* raw, unsigned inValid,
                                      int gateWish, float* wetSq,
                                      int swellActive, double swellDuckStep,
                                      double swellRiseStep,
                                      int swellPluckHold,
                                      int dryOverrideActive,
                                      float dryOverrideValue)
{
    int ch;
    float wetSqLocal = 0.0f;
    float tbScale = 1.0f;
    (void)ch;
        const float rawDry = (inValid & 1u) ? raw[0] : 0.0f;
        const float dryMono = dryOverrideActive ? dryOverrideValue : rawDry;
        const int activeVoices = pl_voice_pool_active_count(eng->pool);
        const int bbActive = (eng->beatboxBypass != 0 && eng->bbSep != NULL);
        const float bbP = bbActive ? eng->bbPercFrame[eng->fifoIdx] : 0.0f;
        const float tbE = (!bbActive && eng->tbActive)
            ? eng->tbEnv[eng->fifoIdx] : 0.0f;
        const float tbR = (tbE > 0.0f) ? eng->tbRaw[eng->fifoIdx] : 0.0f;
        float gsum = pl_voice_pool_gain_sum(eng->pool);
        float norm;

        pl_mix_push(eng->mix, dryMono);

        for (ch = 0; ch < nCh; ch++)
            wetSqLocal += wet[ch] * wet[ch];
        if (nCh > 0) wetSqLocal /= (float)nCh;

        if (PL_ATOMIC_LOAD_RLX(&eng->mixMode) == PL_MIX_SUM_1_OVER_N) {
            norm = 1.0f / gsum;
        } else if (PL_ATOMIC_LOAD_RLX(&eng->mixMode) == PL_MIX_SUM_1_OVER_SQRT_N) {
            norm = 1.0f / sqrtf(gsum);
        } else {
            /* AUTO_AGC (Paket C.1 + Paket S.3 + Paket G):
             * - Vor-Normierung 1/sqrt(gsum) verhindert Pegelspruenge bei
             *   Akkord-Einsaetzen (1 <-> 4 Stimmen).
             * - Vergleich gegen den latenzausgerichteten Dry-Tap statt
             *   gegen den unverzoegerten Eingang (bei Beatbox-Bypass
             *   abzueglich des perkussiven Anteils = verzoegertes harm).
             * - Freeze in Stille/Pausen (< -50 dBFS), waehrend aktivem
             *   Transienten-Bypass (tbE > 0.05), waehrend perkussiver Bursts
             *   sowie waehrend der ersten 20 ms nach Pausen-Einsatz. */
            /* WP-116 Q1: Bei aktivem Audio-Freeze traegt eng->mix den
             * Live-Dry-Override, waehrend der Motor den eingefrorenen
             * rawDry-Puffer verarbeitet (bereits in Zeile ~4121
             * saeuberlich begrenzt/sanitized). Der AGC-Vergleich muss gegen
             * das tatsaechliche Freeze-Quellsignal laufen, sonst regelt
             * Auto AGC bei fallendem Live-Pegel bis zum Minimum herunter. */
            const float dryD = (!dryOverrideActive && eng->mix != NULL)
                ? pl_mix_last_dry(eng->mix) : rawDry;
            const float dryRef = bbActive ? (dryD - bbP) : dryD;
            const float drySq = dryRef * dryRef;
            const int bbPercBurst = bbActive
                && ((bbP * bbP) > (drySq * 1.5f + 1.0e-5f));
            const float baseNorm = (gsum > 1.0f) ? (1.0f / sqrtf(gsum)) : 1.0f;
            const float wetNormSq = wetSqLocal * baseNorm * baseNorm;
            const float actThrSq = 9.0e-6f; /* ~ -50 dBFS (0.003 RMS) */
            int activeNow;

            eng->inRmsFast  += eng->agcFastCoef * (drySq - eng->inRmsFast);
            eng->wetRmsFast += eng->agcFastCoef * (wetNormSq - eng->wetRmsFast);
            activeNow = (gsum >= 0.5f && eng->inRmsFast > actThrSq) ? 1 : 0;

            if (activeNow && !eng->agcWasActive) {
                eng->agcHoldLeft = (int)(0.020 * eng->sampleRate);
            }
            eng->agcWasActive = activeNow;

            if (tbE <= 0.05f && !bbPercBurst && activeNow
                && eng->wetRmsFast > actThrSq
                && eng->swellPos >= 0.95) {
                if (eng->agcHoldLeft > 0) {
                    eng->agcHoldLeft--;
                } else {
                    float rIn, rWet, tgt;
                    eng->inRmsSlow  += eng->agcRmsCoef * (drySq - eng->inRmsSlow);
                    eng->wetRmsSlow += eng->agcRmsCoef * (wetNormSq - eng->wetRmsSlow);
                    rIn = sqrtf(eng->inRmsSlow + 1e-12f);
                    rWet = sqrtf(eng->wetRmsSlow + 1e-12f);
                    tgt = rIn / rWet;
                    if (!isfinite(tgt)) tgt = 1.0f;
                    if (tgt < 0.35f) tgt = 0.35f;   /* max. ~ -9 dB */
                    if (tgt > 2.0f)  tgt = 2.0f;    /* max. +6 dB */
                    eng->agcGain += eng->agcCoef * (tgt - eng->agcGain);
                    if (!isfinite(eng->agcGain)) eng->agcGain = 1.0f;
                }
            }
            norm = baseNorm * eng->agcGain;
        }

        for (ch = 0; ch < nCh; ch++)
            wet[ch] *= norm;

        /* WP-112: Multi-Voice-Pegelnachfuehrung fuer den Transienten-Bypass.
         * Bei 1 Stimme (gsum <= 1.01) exakt 1.0 und Zustand neutral: der
         * Ausgang bleibt 100 % bit-identisch. Bei mehreren Stimmen folgt der
         * Bypass dem stimmhaften Wet/Dry-RMS-Verhaeltnis nach der
         * Normierung, damit Zischlaute bei dekorrelierten Stimmen nicht um
         * +6..+16 dB herausspringen. */
        if (gsum <= 1.01f) {
            eng->tbGainCur  = 1.0f;
            eng->tbRmsPrimed = 0;
            tbScale = 1.0f;
        } else if (!bbActive) {
            /* WP-116 Q1: Gleiche Freeze-Quellreferenz wie im AUTO_AGC-Zweig
             * oben: bei dryOverrideActive traegt eng->mix den Live-Anteil,
             * der Motor verarbeitet aber rawDry (eingefrorener Loop). */
            const float dryD = (!dryOverrideActive && eng->mix != NULL)
                ? pl_mix_last_dry(eng->mix) : rawDry;
            const float drySq = dryD * dryD;
            const float postWetSq = wetSqLocal * norm * norm;

            if (tbE <= 0.05f && drySq > 9.0e-6f && postWetSq > 1.0e-8f
                && eng->swellPos >= 0.95) {
                if (!eng->tbRmsPrimed) {
                    eng->tbDryRmsSq  = drySq;
                    eng->tbWetRmsSq  = postWetSq;
                    eng->tbRmsPrimed = 1;
                } else {
                    eng->tbDryRmsSq += eng->tbRmsCoef
                                     * (drySq - eng->tbDryRmsSq);
                    eng->tbWetRmsSq += eng->tbRmsCoef
                                     * (postWetSq - eng->tbWetRmsSq);
                }
            }
            if (eng->tbRmsPrimed) {
                float tgt = sqrtf(eng->tbWetRmsSq
                                  / (eng->tbDryRmsSq + 1.0e-12f));
                if (!isfinite(tgt)) tgt = 1.0f;
                if (tgt < 0.125f) tgt = 0.125f; /* -18 dB floor */
                if (tgt > 1.25f)  tgt = 1.25f;  /* +2 dB cap */
                eng->tbGainCur += eng->tbGainCoef * (tgt - eng->tbGainCur);
                if (!isfinite(eng->tbGainCur)) eng->tbGainCur = 1.0f;
                tbScale = eng->tbGainCur;
            } else {
                const int mm = PL_ATOMIC_LOAD_RLX(&eng->mixMode);
                tbScale = (mm == PL_MIX_SUM_1_OVER_N)
                    ? (1.0f / sqrtf(gsum)) : 1.0f;
                if (tbE > 0.0f && mm == PL_MIX_SUM_1_OVER_N
                    && !poly_active_factors_uniform(eng))
                    tbScale = 1.0f;
                if (tbScale < 0.125f) tbScale = 0.125f;
                eng->tbGainCur = tbScale;
            }
        }

        /* Paket G / Paket S.3: Bei Beatbox-Bypass perkussiven Anteil
         * latenzausgerichtet mit +0 dB Unity nach dem Stimmen-Mix
         * beimischen; sonst ggf. klassischen Transienten-Bypass. */
        if (bbActive && (activeVoices > 0 || gateWish == PL_POLY_GATE_FORCE_OPEN)) {
            for (ch = 0; ch < nCh; ch++)
                wet[ch] += bbP;
        } else if (tbE > 0.0f && activeVoices > 0) {
            const float tbScaled = tbR * tbScale;
            for (ch = 0; ch < nCh; ch++)
                wet[ch] = (1.0f - tbE) * wet[ch] + tbE * tbScaled;
        }

        /* WP-96 Teil B: optionaler, rein wet-seitiger Attack-Swell.
         * Nur nach Normierung und Beatbox-/TB-Merge, VOR PL_Mix; der
         * Dry-Anteil wird nie beruehrt. 4-ms-Duck bei Stimmlosigkeit,
         * Pluck oder Grain-Flush, danach smoothstep-Rampe ueber die
         * eingestellte Swell-Zeit. */
        if (swellActive) {
            const double sx = (double)((inValid & 1u) ? raw[0] : 0.0f);
            const double sx2 = sx * sx;
            int duck;
            double shaped;

            eng->swellInFast += eng->swellFastCoef
                              * (sx2 - eng->swellInFast);
            eng->swellInSlow += eng->swellSlowCoef
                              * (sx2 - eng->swellInSlow);
            if (eng->swellInFast < 1.0e-24) eng->swellInFast = 0.0;
            if (eng->swellInSlow < 1.0e-24) eng->swellInSlow = 0.0;
            if (eng->swellInFast > 4.0 * eng->swellInSlow
                && eng->swellInFast > 4.0e-4 && !eng->swellGotOnset) {
                eng->swellPluckLeft = swellPluckHold;
            }
            if (eng->swellPluckLeft > 0) eng->swellPluckLeft--;
            if (eng->swellFlushLeft > 0) eng->swellFlushLeft--;
            duck = (eng->detSeen && !eng->detVoiced)
                || (eng->swellPluckLeft > 0)
                || (eng->swellFlushLeft > 0);
            if (duck) {
                eng->swellPos -= swellDuckStep;
                if (eng->swellPos < 0.0) eng->swellPos = 0.0;
            } else {
                eng->swellPos += swellRiseStep;
                if (eng->swellPos > 1.0) eng->swellPos = 1.0;
            }
            shaped = eng->swellPos * eng->swellPos
                   * (3.0 - 2.0 * eng->swellPos);
            for (ch = 0; ch < nCh; ch++)
                wet[ch] *= (float)shaped;
        }
    *wetSq = wetSqLocal;
}

static void poly_process_frame(PL_PolyEngine* eng, int nV, int humActive)
{
    int v;
    int nActiveVoices = 1;
    (void)v;
        const float* voiceIn = eng->inFIFO[0];
        const float* voiceAudio = voiceIn;
        eng->fifoIdx = 0;
        /* WP-111: Basis-Faktoren VOR Transient-Bypass/LPC/Stimmen
         * aktualisieren, damit minActiveFactor und allowLowShelf den
         * aktuellen Frame sehen (keine Seiteneffekte auf die Audiofolge). */
        pl_pe_update_frame_factors(eng, nV);

        /* Paket G: Beatbox-/Gesangs-Trennung VOR LPC und allen Stimmen;
         * bei Aktivierung pausiert der alte Transienten-Bypass. */
        if (eng->beatboxBypass != 0 && eng->bbSep != NULL
            && eng->bbPercRing != NULL && eng->bbPercRingSize > 0) {
            int motorDelay = pl_pe_motor_delay(eng) + eng->lpcLookSamples;
            const int ringMask = eng->bbPercRingMask;
            int j;
            if (motorDelay < 0) motorDelay = 0;
            if (motorDelay > eng->bbPercRingSize - PL_POLY_FRAME_SIZE - 4)
                motorDelay = eng->bbPercRingSize - PL_POLY_FRAME_SIZE - 4;
            pl_beatbox_sep_process(eng->bbSep, eng->inFIFO[0],
                                   eng->bbHarm, eng->bbPerc,
                                   PL_POLY_FRAME_SIZE);
            for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                const int wIdx = (int)(eng->bbPercWritePos
                                       & (long long)ringMask);
                const int rIdx = (int)((eng->bbPercWritePos
                                        - (long long)motorDelay)
                                       & (long long)ringMask);
                eng->bbPercRing[wIdx] = eng->bbPerc[j];
                eng->bbPercFrame[j]   = eng->bbPercRing[rIdx];
                eng->bbPercWritePos++;
            }
            voiceIn = eng->bbHarm;
            eng->tbActive = 0;
        } else if (eng->tb != NULL) {
            int motorDelay;
            if (eng->motor == PL_VOICE_MOTOR_WSOLA) {
                float minF = 1.0f;
                int vv, any = 0;
                for (vv = 0; vv < nV; vv++) {
                    if (!pl_voice_pool_voice_needs_process(eng->pool, vv))
                        continue;
                    if (!any || eng->frameFactor[vv] < minF) minF = eng->frameFactor[vv];
                    any = 1;
                }
                if (!any || !isfinite(minF) || minF <= 0.0f) minF = 1.0f;
                motorDelay = pl_wsola_effective_delay(eng->sampleRate,
                                                      (double)minF);
            } else {
                motorDelay = pl_pe_motor_delay(eng);
            }
            motorDelay += eng->lpcLookSamples;
            pl_transient_bypass_set_enabled(
                eng->tb, PL_ATOMIC_LOAD_RLX(&eng->tbEnabled));
            eng->tbActive = pl_transient_bypass_push(
                eng->tb, eng->inFIFO[0], PL_POLY_FRAME_SIZE,
                eng->detVoiced, motorDelay, eng->tbRaw, eng->tbEnv);
        } else {
            eng->tbActive = 0;
        }

        /* WP-DPF-UI: Live-Telemetrie fuer den Engine X-Ray. Reine
         * Spiegelung bereits vorhandener Diagnosegroessen in entspannte
         * Atomics; keine Aenderung an Klang, Latenz oder Parametern. */
        {
            const int bbActive = (eng->beatboxBypass != 0
                                  && eng->bbSep != NULL);
            float tbPeak = 0.0f;
            if (!bbActive && eng->tbActive) {
                int j;
                for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                    const float a = fabsf(eng->tbEnv[j]);
                    if (a > tbPeak)
                        tbPeak = a;
                }
            }
            PL_ATOMIC_STORE_RLX(&eng->uiBbHarmRms,
                bbActive ? (float)pl_pe_frame_rms(eng->bbHarm,
                                                 PL_POLY_FRAME_SIZE) : 0.0f);
            PL_ATOMIC_STORE_RLX(&eng->uiBbPercRms,
                bbActive ? (float)pl_pe_frame_rms(eng->bbPerc,
                                                 PL_POLY_FRAME_SIZE) : 0.0f);
            PL_ATOMIC_STORE_RLX(&eng->uiTbEnvPeak, tbPeak);
            PL_ATOMIC_STORE_RLX(&eng->uiAgcGain, eng->agcGain);
        }

        /* Gemeinsame LPC-Analyse: EINMAL je Frame und Kanal, sobald
         * mindestens eine klingende Stimme sie braucht. Bedingung exakt wie
         * in den Stimmenpfaden (PRESERVE inkl. Vorlauf und Blende). Damit
         * faellt die Schaetzung von N je Stimme auf 1 je Verbund; bei
         * "Formant aus" aller Stimmen laeuft sie gar nicht. */
        {
            PL_LpcShared* lpcShared =
                pl_voice_pool_get_lpc_shared(eng->pool);
            const int modePreserve = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(
                eng->formantMode);
            /* WP-75: "entfernen" braucht dieselbe Analyse (Whitening) -
             * ohne sie waere der Modus wirkungslos. */
            const int modeRemove = (eng->formantMode
                == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
            /* Im Phase Vocoder wird keine LPC-Analyse benoetigt (er nutzt
             * Cepstrum auf der UI/Engine); Analyse-Last dort sparen. */
            if (lpcShared != NULL
                && eng->motor != PL_VOICE_MOTOR_VOCODER) {
                /* WP-111: Low-Shelf nur bei Down-Pitch/unisono (0 bei
                 * Up-Pitch, damit der -9-dB-Deckel entfaellt). */
                int anyActive = 0;
                int allowShelf = 0;
                int vv;
                for (vv = 0; vv < nV; vv++) {
                    if (!pl_voice_pool_voice_needs_process(eng->pool, vv))
                        continue;
                    anyActive = 1;
                    if (eng->frameFactor[vv] < 0.995f)
                        allowShelf = 1;
                }
                if (!anyActive)
                    allowShelf = 1;
                pl_lpc_shared_set_allow_low_shelf(lpcShared, allowShelf);
                if (eng->detSeen) {
                    pl_lpc_shared_set_source_f0(lpcShared,
                                                (double)eng->detF0,
                                                eng->detVoiced ? 1 : 0);
                }
                {
                    /* WP-87b polish: with an active formant mode the shared
                     * analysis is kept warm even while no voice is active (cold
                     * start / idle pre-roll), so fresh voice slots start on the
                     * LPC path immediately instead of 200 ms direct-path.
                     * Formant = Off keeps the per-voice check (zero analysis). */
                    int anyNeed = (modePreserve || modeRemove) ? 1 : 0;
                    if (!anyNeed) {
                        for (vv = 0; vv < nV; vv++) {
                            PL_Voice* vv_vo = pl_voice_pool_get_voice(eng->pool, vv);
                            if (vv_vo == NULL) continue;
                            if (!pl_voice_pool_voice_needs_process(eng->pool, vv)) continue;
                            if (vv_vo->formantWarm != 0 || vv_vo->formantBlend < 1.0f) {
                                anyNeed = 1;
                                break;
                            }
                        }
                    }
                    if (anyNeed) {
                        const float* sin[1];
                        sin[0] = voiceIn;
                        pl_lpc_shared_process(lpcShared, sin, 1,
                                              PL_POLY_FRAME_SIZE);
                    }
                }
            }
        }

        /* WP-111: optionaler +6,7-ms-Lookahead fuer die Stimmen: Analyse
         * laeuft auf dem unverzoegerten voiceIn, Motoren sehen das um
         * lpcLookSamples verzoegerte Signal. Bei 0 bit-identisch (kein Copy). */
        if (eng->lpcLookSamples > 0 && eng->lpcLookRing != NULL) {
            const int L = eng->lpcLookSamples;
            int j;
            for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                const int wIdx = eng->lpcLookPos & PL_POLY_LPC_LOOK_MASK;
                const int rIdx = (eng->lpcLookPos - L) & PL_POLY_LPC_LOOK_MASK;
                const float inS = voiceIn[j];
                eng->lpcLookRing[wIdx] = inS;
                eng->lpcLookAudio[j] = eng->lpcLookRing[rIdx];
                eng->lpcLookPos = (eng->lpcLookPos + 1)
                                  & PL_POLY_LPC_LOOK_MASK;
            }
            voiceAudio = eng->lpcLookAudio;
        }

        {
            const int nnVoiced = (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0;
            pl_voice_pool_set_nn_voiced(eng->pool, nnVoiced);
        }

        /* Alle vorallokierten Stimmen erhalten denselben Frame ->
           sample-genaue Synchronitaet und identische Latenz. */
        /* WP-110: aktive Stimmenzahl fuer die sanfte Hauch-Skalierung. */
        nActiveVoices = 0;
        {
            int ca;
            for (ca = 0; ca < nV; ca++) {
                if (pl_voice_pool_voice_needs_process(eng->pool, ca))
                    nActiveVoices++;
            }
            if (nActiveVoices < 1)
                nActiveVoices = 1;
        }
        /* WP-112: pro Frame die gueltigen Post-WSOLA-Leaderpuffer leeren. */
        for (v = 0; v < PL_MAX_VOICES; ++v)
            eng->wsolaLeaderValid[v] = 0;
        for (v = 0; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            const float frameF = eng->frameFactor[v];
            if (vo == NULL)
                continue;
            /* Reine IDLE-Stimmen rechnen KEINEN FFT-Frame (Hauptlast-
               Reduktion). Primende Stimmen rechnen weiter (sie primen
               sich ueber ein Frame pro Hop selbst vor). */
            if (!pl_voice_pool_voice_needs_process(eng->pool, v))
                continue;
            /* Audit E / P1.5: nur der aktive Motor ist allokiert. Fehlt sein
             * Handle (Allokationsfehler), bleibt die Stimme stumm - ein
             * Rueckfall auf einen nicht allokierten Vocoder gibt es nicht. */
            {
                const void* motorHandle = NULL;
                if (eng->motor == PL_VOICE_MOTOR_PSOLA)
                    motorHandle = vo->psola;
                else if (eng->motor == PL_VOICE_MOTOR_PSYNC)
                    motorHandle = vo->psync;
                else if (eng->motor == PL_VOICE_MOTOR_WSOLA)
                    motorHandle = vo->wsola;
                else if (eng->motor == PL_VOICE_MOTOR_MULTIRES)
                    motorHandle = vo->multires;
                else
                    motorHandle = vo->engine;
                if (motorHandle == NULL)
                    continue;
            }

            /* WP-101b: 4-ms-Halbkosinus-Eingangsblende fuer frisch
             * gestartete/zurueckgesetzte Stimmen. 0 ms Zusatzlatenz,
             * 0 % Dauer-CPU nach 4 ms. Die gemeinsame LPC-Analyse oben
             * laeuft bewusst weiter auf dem ungeblendeten Eingang.
             *
             * Nur bei LIVE-Signal scharf schalten: Lag im vorigen Frame
             * kein Signal (Kaltstart, Sample-0-Impuls, Taste vor dem
             * Gesang), gibt es keinen 0->Signal-Sprung; die Blende wird
             * sofort als durchgelaufen markiert. Das erhaelt die
             * Bit-Identitaet aller Stille-Start-/Impuls-Tests. */
            const float* vIn = voiceAudio;
            float vInFadeBuf[PL_POLY_FRAME_SIZE];
            if (vo->inFadeLen > 0 && vo->inFadePos == 0
                && eng->prevFramePeak <= 1.0e-4f) {
                /* Kein 0->Signal-Sprung im vorigen Frame: Kaltstart aus
                 * der Stille (oder Sample-0-Impuls). Die Blende waere hier
                 * wirkungslos und wuerde nur die Flanke des ersten Frames
                 * versteilern. */
                vo->inFadePos = vo->inFadeLen;
            }
            if (vo->inFadeLen > 0 && vo->inFadePos < vo->inFadeLen) {
                const int flen = vo->inFadeLen;
                int fi;
                for (fi = 0; fi < PL_POLY_FRAME_SIZE; ++fi) {
                    if (vo->inFadePos < flen) {
                        const float ph = (float)vo->inFadePos / (float)flen;
                        const float w = 0.5f - 0.5f
                            * cosf(3.14159265358979323846f * ph);
                        vInFadeBuf[fi] = voiceAudio[fi] * w;
                        vo->inFadePos++;
                    } else {
                        vInFadeBuf[fi] = voiceAudio[fi];
                    }
                }
                vIn = vInFadeBuf;
            }

            /* WP-98: Formant-Spreizung je Stimme an beide Pfade melden.
             * Ausserhalb der Humanize-Aktivierung immer exakt 1.0, damit
             * kein alter Versatz stehen bleibt. */
            {
                const float fSpread = PL_ATOMIC_LOAD_RLX(
                    &eng->humFormantSpreadPct);
                const float fScale = (humActive && fSpread > 1.0e-4f)
                    ? pl_humanize_voice_formant_scale(eng->humanize, v)
                    : 1.0f;
                pl_voice_pool_set_voice_formant_scale(eng->pool, v,
                                                      fScale);
            }

            if (eng->motor == PL_VOICE_MOTOR_PSOLA && vo->psola != NULL) {
                PL_PolyMotorOps ops;
                float period = 0.0f;
                ops.directHandle  = vo->psola;
                ops.lpcHandle     = vo->psolaLpc;
                ops.reset         = motor_reset_psola;
                ops.processDirect = motor_direct_psola;
                ops.processLpc    = motor_lpc_psola;
                if (eng->detVoiced && eng->detF0 > 0.0f)
                    period = (float)(eng->sampleRate / (double)eng->detF0);
                poly_process_voice_lpc_motor(eng, vo, &ops, vIn, frameF,
                                             period, v, nActiveVoices);
            } else if (eng->motor == PL_VOICE_MOTOR_PSYNC
                       && vo->psync != NULL) {
                PL_PolyMotorOps ops;
                float period = 0.0f;
                ops.directHandle  = vo->psync;
                ops.lpcHandle     = vo->psyncLpc;
                ops.reset         = motor_reset_psync;
                ops.processDirect = motor_direct_psync;
                ops.processLpc    = motor_lpc_psync;
                if (eng->detVoiced && eng->detF0 > 0.0f)
                    period = (float)(eng->sampleRate / (double)eng->detF0);
                poly_process_voice_lpc_motor(eng, vo, &ops, vIn, frameF,
                                             period, v, nActiveVoices);
            } else if (eng->motor == PL_VOICE_MOTOR_WSOLA
                       && vo->wsola != NULL) {
                PL_PolyMotorOps ops;
                ops.directHandle  = vo->wsola;
                ops.lpcHandle     = vo->wsolaLpc;
                ops.reset         = motor_reset_wsola;
                ops.processDirect = motor_direct_wsola;
                ops.processLpc    = motor_lpc_wsola;
                poly_process_voice_lpc_motor(eng, vo, &ops, vIn, frameF,
                                             0.0f, v, nActiveVoices);
            } else if (eng->motor == PL_VOICE_MOTOR_MULTIRES
                       && vo->multires != NULL) {
                PL_PolyMotorOps ops;
                ops.directHandle  = vo->multires;
                ops.lpcHandle     = vo->multiresLpc;
                ops.reset         = motor_reset_multires;
                ops.processDirect = motor_direct_multires;
                ops.processLpc    = motor_lpc_multires;
                poly_process_voice_lpc_motor(eng, vo, &ops, vIn, frameF,
                                             0.0f, v, nActiveVoices);
            } else if (eng->motor == PL_VOICE_MOTOR_VOCODER
                       && vo->engine != NULL) {
                /* WP-90b: erkannten Grundton an die Cepstrum-Formant-Stufe
                 * geben (pitch-adaptive Geometrie). 0,0 bei unvoiced ->
                 * bit-identische feste Geometrie. */
                sparta_pitchShift_setDetectedF0(
                    vo->engine,
                    (eng->detVoiced && eng->detF0 > 0.0f)
                        ? eng->detF0 : 0.0f);
                /* WP-113: Voice Character im Phase Vocoder. Effektstaerke
                 * exakt wie im LPC-Residual-Pfad (Humanize Amount * Voice
                 * Character), nur bei Formant Preserve/Flat. Bei 0 % bleibt
                 * jede Stufe ein bit-identischer Bypass. */
                {
                    const float humAmt =
                        PL_ATOMIC_LOAD_RLX(&eng->humAmount);
                    const float vcPct =
                        PL_ATOMIC_LOAD_RLX(&eng->humVoiceCharPct);
                    const float effVc = humAmt * (vcPct * 0.01f);
                    const int vcSlotOk =
                        (v >= 0 && v < PL_MAX_VOICES);
                    const int vcModeActive =
                        (eng->formantMode
                             == SPARTA_PITCH_SHIFT_FORMANT_PRESERVE
                         || eng->formantMode
                             == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
                    const int vcActive =
                        (effVc > 1.0e-5f && vcSlotOk && vcModeActive) ? 1 : 0;
                    if (vcActive) {
                        float targetF0 = 220.0f * frameF;
                        int vcVoiced;
                        PL_HumanizeChar hc = { 0.0f, 0.0f, 0.0f };
                        float tiltDb, breathGain;
                        uint32_t slotSeed;

                        if (!eng->voiceCharWasActive[v])
                            pl_voice_char_reset(&eng->voiceChar[v]);
                        if (eng->detVoiced && eng->detF0 > 20.0f) {
                            targetF0 = eng->detF0 * frameF;
                        } else if (vo->note >= 0 && vo->note <= 127) {
                            targetF0 = 440.0f * powf(2.0f,
                                ((float)vo->note - 69.0f) / 12.0f);
                        }
                        vcVoiced =
                            (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0;
                        if (eng->humanize != NULL)
                            pl_humanize_voice_char(eng->humanize, v, &hc);
                        tiltDb = pl_voice_char_tilt_db(effVc, targetF0,
                                                       hc.tiltNorm);
                        breathGain = pl_voice_char_breath_gain(
                            effVc, targetF0, nActiveVoices, hc.breathAmt);
                        slotSeed = 0x9E3779B9u
                            ^ (uint32_t)(v + 1) * 0x85EBCA6Bu;
                        sparta_pitchShift_setVoiceChar(
                            vo->engine, effVc, tiltDb, breathGain,
                            vcVoiced, slotSeed);
                        sparta_pitchShift_apply(
                            vo->engine, frameF, PL_POLY_FRAME_SIZE,
                            (float*)vIn, eng->voiceFrame[0]);
                        pl_voice_char_process_post_audio(
                            &eng->voiceChar[v], eng->voiceFrame[0],
                            PL_POLY_FRAME_SIZE, effVc, targetF0,
                            vcVoiced, hc.gritAmt);
                        eng->voiceCharWasActive[v] = 1;
                    } else {
                        sparta_pitchShift_setVoiceChar(
                            vo->engine, 0.0f, 0.0f, 0.0f, 0, 0u);
                        if (vcSlotOk && eng->voiceCharWasActive[v]) {
                            pl_voice_char_reset(&eng->voiceChar[v]);
                            eng->voiceCharWasActive[v] = 0;
                        }
                        sparta_pitchShift_apply(
                            vo->engine, frameF, PL_POLY_FRAME_SIZE,
                            (float*)vIn, eng->voiceFrame[0]);
                    }
                }
            }

            memcpy(vo->outFIFO[0], eng->voiceFrame[0],
                   PL_POLY_FRAME_SIZE * sizeof(float));
            /* Engine lief seit dem letzten Reset -> Spaetere Reaktivierung
             * dieser Stimme braucht Priming (veraltete Puffer). */
            vo->ranSinceReset = 1;
            PL_ATOMIC_ADD_RLX(&eng->ctrFrames, 1ull);
        }

        /* WP-101b: Spitzenwert des ungeblendeten Eingangs dieses Frames
         * fuer die Startentscheidung der naechsten Stimme merken. */
        {
            float peak = 0.0f;
            int pi;
            for (pi = 0; pi < PL_POLY_FRAME_SIZE; ++pi) {
                const float a = fabsf(voiceIn[pi]);
                if (a > peak)
                    peak = a;
            }
            eng->prevFramePeak = peak;
        }
}

/* ------------------------------------------------------------------------- */
/*                              Verarbeitung                                 */
/* ------------------------------------------------------------------------- */

void pl_poly_engine_process(PL_PolyEngine* eng,
                            const float* const* in,
                            float* const* out,
                            int nCh, int nSamples)
{
    int s, ch, v;
    int nV;
    int nProc;
    int gateWish;
    int humActive = 0;
    int swellActive = 0;
    double swellDuckStep = 0.0;
    double swellRiseStep = 1.0;
    int swellPluckHold = 0;

    if (eng == NULL || eng->pool == NULL || eng->mix == NULL || !eng->prepared)
        return;

    if (nCh < 1) nCh = 1;
    if (nCh > PL_MAX_CHANNELS) nCh = PL_MAX_CHANNELS;
    /* Wirksame Stimmenzahl (WP-46 Schritt 2): min(maxVoices, Obergrenze).
     * Im neutralen Default exakt maxVoices -> unveraendertes Verhalten. */
    nV = pl_voice_pool_get_effective_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES) nV = PL_MAX_VOICES;
    /* Audit D1: Stimmen jenseits von maxVoices, die noch klickfrei
     * ausblenden, werden mitverarbeitet/gemischt (sonst identisch nV). */
    nProc = pl_voice_pool_process_limit(eng->pool);
    if (nProc > PL_MAX_VOICES) nProc = PL_MAX_VOICES;
    if (nProc < nV) nProc = nV;

    /* Gate-Wunsch einmal pro Block lesen (atomar, kein Lock). */
    gateWish = PL_ATOMIC_LOAD_RLX(&eng->gateOverride);

    swellActive = poly_prepare_block_swell(eng, &swellDuckStep,
                                           &swellRiseStep,
                                           &swellPluckHold);

    /* WP-92: Alter der Portamento-History einmal pro Block fortschreiben
     * (LEGATO-Fenster und 40-ms-Akkordcluster). Kein Lock, keine Allokation. */
    if (eng->sampleRate > 0.0 && nSamples > 0)
        pl_voice_pool_tick_recent(eng->pool,
            (float)((double)nSamples * 1000.0 / eng->sampleRate));

    /* Multi-Res Split-Frequenz blockgranular auf den Voice-Pool uebertragen
     * (allokationsfrei; Frueh-Ausstieg im Pool bei unveraendertem Wert). */
    pl_voice_pool_set_multires_split_hz(eng->pool,
                                        PL_ATOMIC_LOAD_RLX(&eng->multiResSplitHz));

    poly_update_block_counters(eng, nProc);

    /* Mod-Wheel (CC1) blockgranular glaetten (tau ~ 20 ms). */
    {
        const float modTgt = PL_ATOMIC_LOAD_RLX(&eng->modWheelTarget);
        if (eng->sampleRate > 0.0 && nSamples > 0) {
            const float coef = 1.0f - expf(-(float)nSamples
                                           / (0.020f * (float)eng->sampleRate));
            eng->modWheelCur += coef * (modTgt - eng->modWheelCur);
            if (modTgt == 0.0f && eng->modWheelCur < 1e-6f)
                eng->modWheelCur = 0.0f;
        } else {
            eng->modWheelCur = modTgt;
        }
    }

    humActive = poly_step_block_humanize(eng, nProc, nSamples);

    /* WP-118: Unified Pitch Snap/Pull-Tracker einmal pro Block vor den
     * Stimm-Faktor-Updates fortschreiben. */
    pl_pe_update_pitch_snap_state(eng, nSamples);

    poly_track_voice_factors(eng, nProc);

    /* WP-100: Unison-Reconciler (Fill und Top-up). Laeuft nur ohne
     * Harmony-Panning (MIDI Poly / MIDI Mono) und ist in Off (1x) O(1). */
    if (eng->harmonyPanActive == 0) {
        const float dtMs = (eng->sampleRate > 0.0)
            ? (1000.0f * (float)nSamples / (float)eng->sampleRate) : 2.67f;
        const uint16_t trigMask = pl_voice_pool_reconcile_unison(
            eng->pool, dtMs, PL_ATOMIC_LOAD_RLX(&eng->unisonMonoMode), 0);
        if (trigMask != 0u && eng->humanize != NULL) {
            int hv;
            for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES && hv < PL_MAX_VOICES;
                 ++hv)
                if (trigMask & (uint16_t)(1u << hv))
                    pl_humanize_trigger_voice(eng->humanize, hv);
        }
    }

    /* Pan-Positionen pro Block nach Tonhoehe neu verteilen (der Pool glaettet
       sie sampleweise ~100 ms, damit bestehende Stimmen nicht springen). */
    pl_pe_refresh_pans(eng, nProc);

    for (s = 0; s < nSamples; s++) {
        float wet[PL_MAX_CHANNELS];
        float raw[PL_MAX_CHANNELS];
        unsigned inValid = 0u;
        float wetSq = 0.0f;

        /* In-place-Snapshot (WICHTIG): Der Host-Wrapper darf in[ch] == out[ch]
           uebergeben (in-place). Sobald unten out[ch][s] geschrieben wird, ist
           in[ch][s] unbrauchbar (Kanal 1 wuerde dann den bereits
           ueberschriebenen Ausgang von Kanal 0 lesen). Deshalb werden die
           Rohwerte ALLER Kanaele VOR dem ersten Output-Write lokal gesichert
           und danach ausschliesslich aus diesem Snapshot gespeist: Input-FIFO,
           Quadratsumme/Detektion, Dry-Push in den Dry-Ring und
           Kanal-Auffuellung. Das Plugin ist MONO-INTERN: liegt kein eigener
           Eingang fuer einen Kanal vor, wird aus in[0] (input_1)
           dupliziert; input_2 bleibt reines Steuersignal. Keine Allokation,
           kein API- oder Verhaltensunterschied bei getrennten Puffern. */
        for (ch = 0; ch < nCh; ch++) {
            const float* src = (in[0] != NULL) ? in[0] : in[ch];
            if (src != NULL) {
                raw[ch] = pl_pe_sanitize(src[s]);
                inValid |= (1u << ch);
            } else {
                raw[ch] = 0.0f;
            }
        }

        /* Input aus dem Snapshot in den gemeinsamen Mono-FIFO laden.
         * WP-96 Teil A: Bei aktivem Detector Sync wird NUR dieses Mono-Sample
         * um syncDelaySamples verzoegert; Detektor und Dry-Push bleiben auf
         * dem unverzoegerten Signal. Bei 0 ist der Zweig bit-identisch. */
        if (eng->syncDelaySamples > 0 && eng->syncRing != NULL) {
            float fifoSample = 0.0f;
            int wIdx, rIdx;
            if (inValid & 1u)
                fifoSample = raw[0];
            else if (nCh > 1 && (inValid & 2u))
                fifoSample = raw[1];
            wIdx = (int)(eng->syncWritePos & (long long)eng->syncRingMask);
            rIdx = (int)((eng->syncWritePos
                          - (long long)eng->syncDelaySamples)
                         & (long long)eng->syncRingMask);
            eng->syncRing[wIdx] = fifoSample;
            fifoSample = eng->syncRing[rIdx];
            eng->syncWritePos++;
            eng->inFIFO[0][eng->fifoIdx] = fifoSample;
        } else if (inValid & 1u) {
            eng->inFIFO[0][eng->fifoIdx] = raw[0];
        } else if (nCh > 1 && (inValid & 2u)) {
            eng->inFIFO[0][eng->fifoIdx] = raw[1];
        }

        /* Envelope aller Stimmen um ein Sample fortschreiten. */
        pl_voice_pool_tick(eng->pool);

        /* Rohsumme aller klingenden Noten (inkl. Dekorrelation + Pan).
           Es gibt keine Carrier-Stimme mehr; jede Stimme ist eine Note. */
        for (ch = 0; ch < nCh; ch++)
            wet[ch] = 0.0f;

        for (v = 0; v < nProc; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            if (vo == NULL)
                continue;
            /* Reine IDLE-Stimmen werden vollstaendig uebersprungen: kein
               Allpass-Update, kein Gain, keine Pan-Aktualisierung. */
            if (!pl_voice_pool_voice_needs_process(eng->pool, v))
                continue;
            {
                const float vRaw0 = vo->outFIFO[0][eng->fifoIdx];
                float vRaw = vRaw0;
                /* WP-82: Nur bei aktivem Humanizing wird der Stimmen-Rohwert
                 * durch die Delay-Line und den Mikro-Pegel gefuehrt. Bei
                 * amount == 0 laeuft exakt der Originalausdruck. */
                if (humActive) {
                    vRaw = pl_humanize_process_sample(eng->humanize, v, vRaw0)
                         * pl_humanize_voice_gain(eng->humanize, v);
                }
                for (ch = 0; ch < nCh; ch++)
                    wet[ch] += pl_voice_pool_voice_sample(eng->pool, v, ch,
                                                          vRaw);
            }
        }

        {
            int dryOvActive = 0;
            float dryOvValue = 0.0f;
            if (eng->dryOverride != NULL && s < eng->dryOverrideLen) {
                dryOvActive = 1;
                dryOvValue = pl_pe_sanitize(eng->dryOverride[s]);
            }
            poly_mix_sample_agc_swell(eng, nCh, wet, raw, inValid,
                                      gateWish, &wetSq, swellActive,
                                      swellDuckStep, swellRiseStep,
                                      swellPluckHold,
                                      dryOvActive, dryOvValue);
        }

        /* Dry/Wet-Mischung, Wet-Gate und Limiter ueber PL_Mix (WP-26/S5b).
           Dry-Quelle ist der ROHWERT-Snapshot von input_1 (bereits oben per
           pl_mix_push eingereiht); das Gate haengt ausschliesslich vom
           Notenzustand ab (offen, solange eine Stimme klingt bzw. gehalten
           wird). Dry wird nie gemutet; es kommt latenzausgeglichen 1:1 auf
           beiden Kanaelen durch. */
        {
            int gateOpen;

            /* WP-46 Schritt 2: Gate-Wunsch von aussen. NEUTRAL (Default) leitet
             * das Gate unveraendert aus dem Notenzustand ab; OPEN/CLOSED
             * erzwingen es. Die Blende (10 ms) kommt aus pl_mix, es gibt keine
             * zweite Konstante. Der Dry-Anteil ist davon nie betroffen. */
            if (gateWish == PL_POLY_GATE_FORCE_OPEN)
                gateOpen = 1;
            else if (gateWish == PL_POLY_GATE_FORCE_CLOSED)
                gateOpen = 0;
            else if (gateWish == PL_POLY_GATE_FROM_VOICED)
                gateOpen = (eng->detVoiced != 0) ? 1 : 0;
            else
                gateOpen = (pl_voice_pool_active_count(eng->pool) > 0) ? 1 : 0;

            pl_mix_tick(eng->mix, gateOpen);
            {
                float mixOut[PL_MAX_CHANNELS];
                pl_mix_mix_frame(eng->mix, wet, mixOut, nCh);
                for (ch = 0; ch < nCh; ch++) {
                    if (out[ch] != NULL)
                        out[ch][s] = mixOut[ch];
                }
            }
        }

        /* Wet-RMS fuer UI/Diagnose mitschreiben. */
        eng->lastWetRms += eng->agcCoef * (wetSq - eng->lastWetRms);

        /* FIFO/Hop fortschreiten. */
        eng->fifoIdx++;
        if (eng->fifoIdx >= PL_POLY_FRAME_SIZE)
            poly_process_frame(eng, nProc, humActive);
    }

    /* WP-92 (Follow-up): Live-Telemetrie NACH dem Block. Der Piano-Roll zeigt
     * damit den tatsaechlich anliegenden (ggf. gleitenden) Faktor statt des
     * gesprungenen Ziels; Idle/Priming/Stealing melden 0. */
    for (v = 0; v < nProc; v++) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        if (vo == NULL)
            continue;
        if (vo->state == PL_VOICE_IDLE || vo->state == PL_VOICE_PRIMING
            || vo->state == PL_VOICE_STEALING)
            vo->appliedFactor = 0.0f;
        else
            vo->appliedFactor =
                pl_voice_pool_get_smoothed_factor(eng->pool, v);
    }

    /* Pro-Stimme-Vibrato-LFO deterministisch um nSamples fortschreiben. */
    if (eng->sampleRate > 0.0 && nSamples > 0) {
        const double twoPi = 2.0 * 3.14159265358979323846;
        for (v = 0; v < PL_MAX_VOICES; v++) {
            const double hz = 5.0 + 0.08 * (double)v;
            eng->lfoPhase[v] += twoPi * hz * (double)nSamples / eng->sampleRate;
            if (eng->lfoPhase[v] >= twoPi)
                eng->lfoPhase[v] = fmod(eng->lfoPhase[v], twoPi);
        }
    }

    /* WP-96: Onset-Merker gilt nur fuer den gerade verarbeiteten Block. */
    eng->swellGotOnset = 0;

    /* WP-114: Der Dry-Override gilt genau fuer diesen process()-Aufruf. */
    eng->dryOverride = NULL;
    eng->dryOverrideLen = 0;
}

