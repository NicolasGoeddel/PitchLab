/*
 * PitchLab - WP-101b: MIDI-Poly Note-On Anti-Click (MO1..MO5)
 *
 * Problem: Startet eine Stimme, waehrend bereits ein Dauerton am Eingang
 * liegt, springt das Signal in den frisch genullten Motor-Puffern von 0 auf
 * den Live-Wert. Dieser Sprung erreicht den Ausgang als Klick, sobald die
 * Stimme schon hoerbar ist (frische Stimme nach kurzer Motorlatenz, wieder-
 * verwendete Stimme, Steal) oder wenn der Phase Vocoder beim schnellen
 * Re-Trigger alten FIFO-Zustand mit der neuen Note kollidieren laesst.
 *
 * Fix (WP-101b): eine 4-ms-Halbkosinus-Eingangsblende je Stimme plus der
 * fehlende sparta_pitchShift_reset() beim Zuruecksetzen einer Stimme.
 * Die Blende greift nur, wenn im vorigen 128-Sample-Frame Live-Signal lag;
 * Kaltstart aus Stille und Sample-0-Impulse bleiben bit-identisch.
 *
 * Messgroesse: groesster 1-Sample-Sprung im Onset-Fenster geteilt durch den
 * groessten 1-Sample-Sprung im eingeschwungenen Zustand derselben Note
 * (dimensionslos, motor-/formantunabhaengig). Werte < 1.25..1.40 bedeuten
 * "kein impulsartiger Sprung", deutlich groessere Werte einen Klick.
 *
 *   MO1  WSOLA (Formant Off & Preserve), Note-On auf Signalspitze:
 *        frisch + wiederverwendet, abwaerts (-7 st), unity, aufwaerts,
 *        inkl. Detector Sync Auto. Quote <= 1.25.
 *   MO2  Phase Vocoder (Off & Preserve), -7 st, frisch + wiederverwendet.
 *        Quote <= 1.35.
 *   MO3  Phase Vocoder FastRetrig (10 ms nach Note-Off) und Voice-Steal:
 *        alter Fehler 4.79x / 2.37x, jetzt <= 1.40, keine NaN/Inf.
 *   MO4  PSOLA / PSYNC / Multi-Res: finit, begrenzte Onset-Steigung (<= 1.50).
 *   MO5  Legato-/Mono-Takeover-Nichtregression (in-place-Nachziehen schaltet
 *        die Eingangsblende NICHT neu scharf; kein Pegel-Einbruch) und
 *        RT-Guard (0 Allokationen/0 Locks ueber Note-On/Off/Steal-Zyklen).
 *
 * Reines C11, keine Referenzdateien, deterministisch, Label "core".
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_voice_pool.h"
#include "pl_rt_guard.h"

#define MO_SR        ( 48000 )
#define MO_BLOCK     ( 128 )
#define MO_PI        ( 3.14159265358979323846 )

static int g_failures;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_failures++;
}

/* Kontinuierlicher synthetischer Vokal um 150 Hz (formantartige
 * Harmonischen-Huellkurve) - gleiche Anregung wie die Phase-0-Messung. */
static void make_continuous_vocal(float* dst, int n, double f0)
{
    int i, k;
    for (i = 0; i < n; ++i) {
        double t = (double)i / (double)MO_SR;
        double v = 0.0;
        for (k = 1; k <= 30; ++k) {
            double fk = f0 * (double)k;
            double g1, g2;
            if (fk > 8000.0)
                break;
            g1 = 1.0 / sqrt(1.0 + pow((fk - 730.0) / 60.0, 2.0));
            g2 = 1.0 / sqrt(1.0 + pow((fk - 1090.0) / 80.0, 2.0));
            v += ((g1 + 0.6 * g2) / (double)k) * cos(2.0 * MO_PI * fk * t);
        }
        dst[i] = (float)(0.25 * v);
    }
}

static void init_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = d ? (float)d->def : 0.0f;
    }
    b->generation = 1;
    b->value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
    b->value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_SNAP_TO_NOTE; /* Target Note */
    b->value[PL_PARAM_DRY_WET]         = 100.0f; /* nur Wet: Stimme messen */
    b->value[PL_PARAM_MAX_VOICES]      = 8.0f;
}

/* ------------------------------------------------------------------ */
/* Szenario-Renderer (ein Note-On je Eintrag, optional ueberlappend)   */
/* ------------------------------------------------------------------ */

typedef struct {
    const char* tag;
    int motor;
    int formant;
    int detSync;
    int maxVoices;
    int nNotes;
    int on[6];
    int off[6];
    int note[6];
} MoScenario;

typedef struct {
    double ratio;       /* onsetMax / steadyStep */
    int    firstNZ;     /* relative zum Note-On, -1 = nie */
    double first16;     /* onsetMax der ersten 16 Samples nach firstNZ */
} MoNoteResult;

static int all_finite(const float* a, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(a[i]))
            return 0;
    return 1;
}

/* Rendert ein Szenario und liefert je Note die Onset-Quote. Rueckgabe 1 bei
 * Erfolg, 0 bei Allokations-/Infrastrukturfehler. */
static int render_scenario(const float* in, int N, const MoScenario* sc,
                           MoNoteResult* res)
{
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    float* outL;
    float* outR;
    int pos, i, ni;
    int lat;

    if (inst == NULL)
        return 0;
    outL = (float*)calloc((size_t)N, sizeof(float));
    outR = (float*)calloc((size_t)N, sizeof(float));
    if (outL == NULL || outR == NULL) {
        free(outL);
        free(outR);
        pl_instance_destroy(&inst);
        return 0;
    }

    init_defaults(&b);
    b.value[PL_PARAM_ENGINE_MOTOR]       = (float)sc->motor;
    b.value[PL_PARAM_FORMANT_MODE]       = (float)sc->formant;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE] = (float)sc->detSync;
    b.value[PL_PARAM_MAX_VOICES]         = (float)sc->maxVoices;

    pl_instance_prepare(inst, MO_SR, MO_BLOCK, 2, 2, &b);
    pl_instance_set_motor(inst, sc->motor);
    pl_instance_service(inst);
    pl_instance_set_formant_mode(inst, sc->formant);
    pl_instance_service(inst);

    for (pos = 0; pos < N; pos += MO_BLOCK) {
        int len = (N - pos < MO_BLOCK) ? (N - pos) : MO_BLOCK;
        PL_MidiInEvent ev[8] = {0};

        int nEv = 0;
        for (ni = 0; ni < sc->nNotes; ++ni) {
            if (sc->on[ni] >= pos && sc->on[ni] < pos + len) {
                ev[nEv].type = PL_MIDIIN_NOTE_ON;
                ev[nEv].sampleOffset = sc->on[ni] - pos;
                ev[nEv].channel = 1;
                ev[nEv].note = sc->note[ni];
                ev[nEv].velocity = 110;
                ev[nEv].value = 0;
                nEv++;
            }
            if (sc->off[ni] >= pos && sc->off[ni] < pos + len) {
                ev[nEv].type = PL_MIDIIN_NOTE_OFF;
                ev[nEv].sampleOffset = sc->off[ni] - pos;
                ev[nEv].channel = 1;
                ev[nEv].note = sc->note[ni];
                ev[nEv].velocity = 0;
                ev[nEv].value = 0;
                nEv++;
            }
        }
        {
            const float* pin[2] = { in + pos, in + pos };
            float* pout[2] = { outL + pos, outR + pos };
            int no = 0;
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 2, 2, len, ev, nEv, oev,
                                PL_INSTANCE_MAX_OUT_EVENTS, &no);
            pl_instance_service(inst);
        }
    }

    lat = pl_instance_latency(inst);

    for (ni = 0; ni < sc->nNotes; ++ni) {
        int on = sc->on[ni];
        int off = sc->off[ni];
        int firstNZ = -1;
        int hi;
        float onsetMax = 0.0f;
        float first16 = 0.0f;
        float steady = 0.0f;

        res[ni].ratio = 0.0;
        res[ni].firstNZ = -1;
        res[ni].first16 = 0.0;

        for (i = on; i < off && i < on + lat + 2400; ++i) {
            if (fabsf(outL[i]) > 1e-4f) {
                firstNZ = i;
                break;
            }
        }
        /* Onset-Fenster: Note-On bis Motorlatenz + 50 ms. Bewusst NICHT am
         * ersten Nichtnull-Sample abgeschnitten, weil bei FastRetrig/Steal
         * der alte Stimmenrest noch klingt und der Kollisionsklick erst an
         * der Latenzgrenze der neuen Note liegt. */
        hi = on + lat + 2400;
        if (hi > off) hi = off;
        for (i = on + 1; i < hi; ++i) {
            float d = fabsf(outL[i] - outL[i - 1]);
            if (d > onsetMax)
                onsetMax = d;
        }
        if (firstNZ > 0) {
            int k;
            for (k = 1; k <= 16; ++k) {
                float d;
                if (firstNZ + k >= N)
                    break;
                d = fabsf(outL[firstNZ + k] - outL[firstNZ + k - 1]);
                if (d > first16)
                    first16 = d;
            }
        }
        for (i = off - 2400; i < off - 128; ++i) {
            float d = fabsf(outL[i] - outL[i - 1]);
            if (d > steady)
                steady = d;
        }

        res[ni].firstNZ = (firstNZ > 0) ? (firstNZ - on) : -1;
        if (steady > 1.0e-6f) {
            res[ni].ratio = (double)(onsetMax / steady);
            res[ni].first16 = (double)(first16 / steady);
        }
    }

    {
        int ok = all_finite(outL, N) && all_finite(outR, N);
        free(outL);
        free(outR);
        pl_instance_destroy(&inst);
        if (!ok)
            return 0;
    }
    return 1;
}

/* Ein Szenario auswerten: alle Noten <= limit, erste 16 Samples nach firstNZ
 * <= limit, firstNZ vorhanden. `peakCheck` prueft |in[on]| >= 0.24 fuer die
 * erste (frische) Note. */
static void check_scenario(const float* in, int N, const MoScenario* sc,
                           double limit, int peakCheck)
{
    MoNoteResult res[6];
    int ni;
    int ok = 1;
    char detail[220];
    double worst = 0.0;

    if (!render_scenario(in, N, sc, res)) {
        snprintf(detail, sizeof(detail), "%s: Render fehlgeschlagen/NaN", sc->tag);
        report(sc->tag, 0, detail);
        return;
    }
    if (peakCheck && fabs((double)in[sc->on[0]]) < 0.24) {
        snprintf(detail, sizeof(detail),
                 "%s: Note-On nicht in Signalmitte (|in[on]|=%.3f)",
                 sc->tag, (double)in[sc->on[0]]);
        report(sc->tag, 0, detail);
        return;
    }
    for (ni = 0; ni < sc->nNotes; ++ni) {
        if (res[ni].firstNZ < 0)
            ok = 0;
        if (res[ni].ratio > limit)
            ok = 0;
        /* Die ersten 16 Samples nach dem ersten Nichtnull-Sample duerfen
         * ebenfalls nicht steiler als das eingeschwungene Signal sein
         * (kein Impuls direkt am Einsatz). */
        if (res[ni].first16 > limit)
            ok = 0;
        if (res[ni].ratio > worst)
            worst = res[ni].ratio;
    }
    snprintf(detail, sizeof(detail),
             "%s: max %.2fx (Grenze %.2fx), firstNZ %s",
             sc->tag, worst, limit,
             res[0].firstNZ >= 0 ? "ok" : "fehlt");
    report(sc->tag, ok, detail);
}

/* ------------------------------------------------------------------ */
/* MO1: WSOLA                                                          */
/* ------------------------------------------------------------------ */

static void test_mo1(const float* in, int N)
{
    static const MoScenario s1 = { "MO1a WSOLA Off -7st/unity/up", 3, 0, 0, 8, 3,
                                   { 24000, 52160, 80000 },
                                   { 38400, 66560, 94400 },
                                   { 43, 50, 64 } };
    static const MoScenario s2 = { "MO1b WSOLA Preserve -7st/unity", 3, 1, 0, 8, 2,
                                   { 24000, 52160 },
                                   { 38400, 66560 },
                                   { 43, 50 } };
    static const MoScenario s3 = { "MO1c WSOLA Off DetSync-Auto up/unity", 3, 0, 1, 8, 2,
                                   { 24000, 52160 },
                                   { 38400, 66560 },
                                   { 64, 50 } };
    check_scenario(in, N, &s1, 1.25, 1);
    check_scenario(in, N, &s2, 1.25, 1);
    check_scenario(in, N, &s3, 1.25, 1);
}

/* ------------------------------------------------------------------ */
/* MO2: Phase Vocoder                                                  */
/* ------------------------------------------------------------------ */

static void test_mo2(const float* in, int N)
{
    static const MoScenario s1 = { "MO2a Vocoder Off -7st frisch/reuse", 0, 0, 0, 8, 2,
                                   { 24000, 52160 },
                                   { 38400, 66560 },
                                   { 43, 43 } };
    static const MoScenario s2 = { "MO2b Vocoder Preserve -7st frisch/reuse", 0, 1, 0, 8, 2,
                                   { 24000, 52160 },
                                   { 38400, 66560 },
                                   { 43, 43 } };
    check_scenario(in, N, &s1, 1.35, 1);
    check_scenario(in, N, &s2, 1.35, 1);
}

/* ------------------------------------------------------------------ */
/* MO3: Phase Vocoder FastRetrig & Voice-Steal                         */
/* ------------------------------------------------------------------ */

static void test_mo3(const float* in, int N)
{
    static const MoScenario retrig = { "MO3a Vocoder FastRetrig 10ms", 0, 0, 0, 8, 4,
                                       { 24000, 36480, 48480, 72000 },
                                       { 36000, 48000, 64000, 88000 },
                                       { 64, 64, 67, 69 } };
    static const MoScenario steal = { "MO3b Vocoder Voice-Steal", 0, 0, 0, 2, 4,
                                      { 24000, 32000, 48000, 64000 },
                                      { 96000, 96000, 96000, 96000 },
                                      { 60, 64, 67, 72 } };
    check_scenario(in, N, &retrig, 1.40, 0);
    check_scenario(in, N, &steal, 1.40, 0);
}

/* ------------------------------------------------------------------ */
/* MO4: PSOLA / PSYNC / Multi-Res                                      */
/* ------------------------------------------------------------------ */

static void test_mo4(const float* in, int N)
{
    static const MoScenario psola = { "MO4a PSOLA Off", 1, 0, 0, 8, 2,
                                      { 24000, 52160 }, { 38400, 66560 },
                                      { 50, 64 } };
    static const MoScenario psync = { "MO4b PSYNC Off", 2, 0, 0, 8, 2,
                                      { 24000, 52160 }, { 38400, 66560 },
                                      { 50, 64 } };
    static const MoScenario mr    = { "MO4c Multi-Res Off", 4, 0, 0, 8, 2,
                                      { 24000, 52160 }, { 38400, 66560 },
                                      { 50, 64 } };
    check_scenario(in, N, &psola, 1.50, 1);
    check_scenario(in, N, &psync, 1.50, 1);
    check_scenario(in, N, &mr, 1.50, 1);
}

/* ------------------------------------------------------------------ */
/* MO5a: strukturelle Blenden-Buchhaltung (Voice-Pool)                 */
/* ------------------------------------------------------------------ */

static void test_mo5_blend_state(void)
{
    PL_VoicePool* pool = pl_voice_pool_create();
    PL_Voice* vo;
    int v;
    int ok = 1;
    int expectLen;
    char detail[200];

    /* Laenge dynamisch aus der Konstante (4 ms bei 48 kHz = 192 Samples). */
    expectLen = (int)lround((double)PL_VOICE_IN_FADE_MS * 0.001 * (double)MO_SR);
    if (expectLen < 1)
        expectLen = 1;

    if (pool == NULL) {
        report("MO5a Blenden-Buchhaltung", 0, "Pool-Allokation fehlgeschlagen");
        return;
    }
    pl_voice_pool_set_motor(pool, PL_VOICE_MOTOR_WSOLA);
    pl_voice_pool_set_max_voices(pool, 8);
    pl_voice_pool_prepare(pool, (double)MO_SR, 1);

    v = pl_voice_pool_note_on_vel(pool, 50, 110, 1.0f);
    vo = pl_voice_pool_get_voice(pool, v);
    ok = ok && (vo != NULL && vo->inFadeLen == expectLen
                && vo->inFadePos == 0);

    /* Blende "durchgelaufen" simulieren. */
    vo->inFadePos = vo->inFadeLen;
    /* In-place Legato-/Mono-Takeover darf NICHT neu scharf schalten. */
    pl_voice_pool_takeover_note_vel(pool, 55, 110, 1.2f);
    ok = ok && (vo->inFadePos == vo->inFadeLen);
    /* In-place Harmonie-Retune einer laufenden Stimme ebenfalls nicht. */
    pl_voice_pool_activate_slot(pool, v, 57, 110, 1.3f);
    ok = ok && (vo->inFadePos == vo->inFadeLen);

    /* Reset schaltet wieder scharf. */
    pl_voice_pool_reset(pool);
    ok = ok && (vo->inFadePos == 0 && vo->inFadeLen == expectLen);

    /* Frische Allokation scharf. */
    v = pl_voice_pool_note_on_vel(pool, 60, 110, 1.0f);
    vo = pl_voice_pool_get_voice(pool, v);
    ok = ok && (vo != NULL && vo->inFadePos == 0);

    /* Wiederverwendete (seit Reset gelaufene) Stimme beim Note-On scharf. */
    if (vo != NULL) {
        vo->ranSinceReset = 1;
        vo->inFadePos = vo->inFadeLen;
        vo->state = PL_VOICE_IDLE;
        v = pl_voice_pool_note_on_vel(pool, 62, 110, 1.0f);
        vo = pl_voice_pool_get_voice(pool, v);
        ok = ok && (vo != NULL && vo->inFadePos == 0);
    }

    pl_voice_pool_destroy(&pool);
    snprintf(detail, sizeof(detail),
             "Fade=%d Samples (%.1f ms); frisch/Reset scharf, "
             "in-place unangetastet",
             expectLen, (double)PL_VOICE_IN_FADE_MS);
    report("MO5a Blenden-Buchhaltung", ok, detail);
}

/* ------------------------------------------------------------------ */
/* MO5b: MIDI-Mono-Legato ohne Pegel-Einbruch (end-to-end)             */
/* ------------------------------------------------------------------ */

static void test_mo5_legato(void)
{
    const int N = 3 * MO_SR;
    float* in = (float*)malloc((size_t)N * sizeof(float));
    float* outL = (float*)calloc((size_t)N, sizeof(float));
    float* outR = (float*)calloc((size_t)N, sizeof(float));
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int pos, i;
    int ok = 1;
    char detail[200];

    if (in == NULL || outL == NULL || outR == NULL || inst == NULL) {
        free(in); free(outL); free(outR);
        pl_instance_destroy(&inst);
        report("MO5b MIDI-Mono-Legato", 0, "Allokation fehlgeschlagen");
        return;
    }
    make_continuous_vocal(in, N, 150.0);
    init_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_MONO;
    b.value[PL_PARAM_MAX_VOICES]   = 8.0f;
    pl_instance_prepare(inst, MO_SR, MO_BLOCK, 2, 2, &b);

    /* Note 50 ab 0,5 s; Note 55 ab 1,5 s OHNE Note-Off der 50 -> Mono-
     * Takeover auf der laufenden Stimme (kein Nachpriming, keine Blende). */
    for (pos = 0; pos < N; pos += MO_BLOCK) {
        int len = (N - pos < MO_BLOCK) ? (N - pos) : MO_BLOCK;
        PL_MidiInEvent ev[2] = {0};

        int nEv = 0;
        if (24000 >= pos && 24000 < pos + len) {
            ev[nEv].type = PL_MIDIIN_NOTE_ON;
            ev[nEv].sampleOffset = 24000 - pos;
            ev[nEv].channel = 1;
            ev[nEv].note = 50;
            ev[nEv].velocity = 110;
            ev[nEv].value = 0;
            nEv++;
        }
        if (72000 >= pos && 72000 < pos + len) {
            ev[nEv].type = PL_MIDIIN_NOTE_ON;
            ev[nEv].sampleOffset = 72000 - pos;
            ev[nEv].channel = 1;
            ev[nEv].note = 55;
            ev[nEv].velocity = 110;
            ev[nEv].value = 0;
            nEv++;
        }
        {
            const float* pin[2] = { in + pos, in + pos };
            float* pout[2] = { outL + pos, outR + pos };
            int no = 0;
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 2, 2, len, ev, nEv, oev,
                                PL_INSTANCE_MAX_OUT_EVENTS, &no);
            pl_instance_service(inst);
        }
    }

    {
        /* Kalibrierung: der Gleitvorgang selbst laesst die Fenster-RMS
         * bereits vor dem Fix auf ~25 % des Vorher-Pegels absinken (Amplitude
         * folgt waehrend des Glides, kein Aussetzer; vorher 25,4 % / nachher
         * 24,9 % gemessen). Der Test prueft daher gegen einen deutlichen
         * Abriss (<= 20 %) und zusaetzlich auf echte Null-Laeufe. */
        double pre = 0.0, minWin = 1.0e9;
        int w, nWin = 0;
        int start = 60000, end = 84000;
        int zeroRun = 0, maxZeroRun = 0;
        for (i = start; i < 70000; ++i)
            pre += (double)outL[i] * (double)outL[i];
        pre = sqrt(pre / 10000.0);
        for (w = start; w + 240 <= end; w += 120) {
            double s = 0.0;
            for (i = w; i < w + 240; ++i)
                s += (double)outL[i] * (double)outL[i];
            s = sqrt(s / 240.0);
            if (s < minWin)
                minWin = s;
            nWin++;
        }
        for (i = 48000; i < 96000; ++i) {
            if (fabsf(outL[i]) < 1.0e-6f) {
                zeroRun++;
                if (zeroRun > maxZeroRun)
                    maxZeroRun = zeroRun;
            } else {
                zeroRun = 0;
            }
        }
        if (pre < 1.0e-4 || !all_finite(outL, N)) {
            ok = 0;
        } else if (minWin < 0.20 * pre) {
            ok = 0;
        }
        if (maxZeroRun > 64)   /* kein hoerbarer Aussetzer */
            ok = 0;
        snprintf(detail, sizeof(detail),
                 "preRMS=%.4f minRMS=%.4f (%.0f%%, %d Fenster), "
                 "Null-Lauf=%d Samples",
                 pre, minWin, pre > 1e-9 ? 100.0 * minWin / pre : 0.0,
                 nWin, maxZeroRun);
    }
    report("MO5b MIDI-Mono-Legato ohne Einbruch", ok, detail);
    free(in); free(outL); free(outR);
    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------ */
/* MO5c: RT-Guard ueber Note-On/Off/Steal-Zyklen (WSOLA + Vocoder)     */
/* ------------------------------------------------------------------ */

static int mo5_rt_motor(int motor)
{
    const int N = 2 * MO_SR;
    float* in = (float*)malloc((size_t)N * sizeof(float));
    float* outL = (float*)calloc((size_t)N, sizeof(float));
    float* outR = (float*)calloc((size_t)N, sizeof(float));
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int on[4]  = { 12000, 24000, 36000, 48000 };
    int off[4] = { 20000, 34000, 46000, 76000 };
    int note[4] = { 60, 64, 67, 50 };
    int pos, ni;
    int ok = 1;

    if (in == NULL || outL == NULL || outR == NULL || inst == NULL) {
        free(in); free(outL); free(outR);
        pl_instance_destroy(&inst);
        return 0;
    }
    make_continuous_vocal(in, N, 150.0);
    init_defaults(&b);
    b.value[PL_PARAM_ENGINE_MOTOR] = (float)motor;
    b.value[PL_PARAM_MAX_VOICES]   = 2.0f;   /* Steal erzwungen */
    pl_instance_prepare(inst, MO_SR, MO_BLOCK, 2, 2, &b);
    pl_instance_set_motor(inst, motor);
    pl_instance_service(inst);

    pl_rt_guard_reset();
    for (pos = 0; pos < N; pos += MO_BLOCK) {
        int len = (N - pos < MO_BLOCK) ? (N - pos) : MO_BLOCK;
        PL_MidiInEvent ev[8] = {0};

        int nEv = 0;
        for (ni = 0; ni < 4; ++ni) {
            if (on[ni] >= pos && on[ni] < pos + len) {
                ev[nEv].type = PL_MIDIIN_NOTE_ON;
                ev[nEv].sampleOffset = on[ni] - pos;
                ev[nEv].channel = 1;
                ev[nEv].note = note[ni];
                ev[nEv].velocity = 110;
                ev[nEv].value = 0;
                nEv++;
            }
            if (off[ni] >= pos && off[ni] < pos + len) {
                ev[nEv].type = PL_MIDIIN_NOTE_OFF;
                ev[nEv].sampleOffset = off[ni] - pos;
                ev[nEv].channel = 1;
                ev[nEv].note = note[ni];
                ev[nEv].velocity = 0;
                ev[nEv].value = 0;
                nEv++;
            }
        }
        {
            const float* pin[2] = { in + pos, in + pos };
            float* pout[2] = { outL + pos, outR + pos };
            int no = 0;
            pl_rt_guard_enter("midi_poly_onset MO5c");
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 2, 2, len, ev, nEv, oev,
                                PL_INSTANCE_MAX_OUT_EVENTS, &no);
            pl_rt_guard_exit();
            pl_instance_service(inst);
        }
    }
    if (!all_finite(outL, N) || !all_finite(outR, N))
        ok = 0;
    if (pl_rt_guard_mechanism_available()
        && pl_rt_guard_violation_count() != 0)
        ok = 0;

    free(in); free(outL); free(outR);
    pl_instance_destroy(&inst);
    return ok;
}

static void test_mo5_rt(void)
{
    int okVoc = mo5_rt_motor(PL_VOICE_MOTOR_VOCODER);
    int okWso = mo5_rt_motor(PL_VOICE_MOTOR_WSOLA);
    char detail[200];
    snprintf(detail, sizeof(detail),
             "Vocoder=%s WSOLA=%s, Allokationen/Locks=%d (%s)",
             okVoc ? "ok" : "fail", okWso ? "ok" : "fail",
             (int)pl_rt_guard_violation_count(),
             pl_rt_guard_mechanism_name());
    report("MO5c RT-Guard Note-On/Off/Steal", okVoc && okWso, detail);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    const int N = 3 * MO_SR;
    float* in = (float*)malloc((size_t)N * sizeof(float));

    printf("PitchLab WP-101b - MIDI-Poly Note-On Anti-Click (MO1..MO5)\n");
    if (in == NULL)
        return 1;
    make_continuous_vocal(in, N, 150.0);

    test_mo1(in, N);
    test_mo2(in, N);
    test_mo3(in, N);
    test_mo4(in, N);
    test_mo5_blend_state();
    test_mo5_legato();
    test_mo5_rt();

    free(in);
    printf("%s (%d Fehler)\n", g_failures == 0 ? "OK" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
