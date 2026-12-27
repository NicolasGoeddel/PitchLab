/*
 * PitchLab - Paket M Regressionstests (MIDI-Expressivitaet & 16 Stimmen)
 *
 * Prueft:
 *   M1  16-Stimmen-Polyphonie, Allpass-Stabilitaet (Stimmen 8..15), Idle-Skip
 *   M2  Stufenlose Velocity-Tiefe (0 %, 50 %, 100 %)
 *   M3  Organisches Pro-Stimme-Mod-Wheel-Vibrato (CC1 + modDepthCents) +
 *       Neutralitaet bei 0 + Test ueber alle 4 Motoren
 *   M4  Aftertouch (Aus / Lautstaerke / Vibrato — Channel & Poly Aftertouch)
 *   M5  Unabhaengiges pitchWheelRange in ALLEN 4 Modi (FREE, REFERENCE,
 *       MIDI_MONO, MIDI_POLY) + Entkopplung von bendRange (MIDI Out)
 *   M6  16-Stimmen-Stresstest mit allen Event-Typen + RT-Guard (0 Verstoesse)
 *   UNIF1-4  WP-118: Unified Pitch Snap (0/50/100 %), Pitch Pull (1 s),
 *            +-0.65 st Hysterese / 28 ms Debounce, RT-Guard & NaN/Inf-Schutz
 *   UNIF5    WP-118b: UI-Telemetrie-Seqlock (uiF0 + uiVoiceFactor[] synchron)
 *
 * Reines C11, kein JUCE. ctest `midi_expressivity` (Label core).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_poly_swap.h"
#include "pl_voice_pool.h"
#include "pl_rt_guard.h"

#define ME_SR    ( 48000 )
#define ME_BLK   ( 128 )
#define ME_PI    ( 3.14159265358979323846 )

static int g_failures = 0;

static void check(int cond, const char* tag, const char* detail)
{
    printf("  [%s] %-4s %s\n", cond ? "PASS" : "FAIL", tag,
           detail != NULL ? detail : "");
    if (!cond)
        g_failures++;
}

static void init_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 1;
}

static void gen_sine(float* buf, int n, double hz, float amp, double* phase)
{
    int i;
    double ph = (phase != NULL) ? *phase : 0.0;
    const double inc = 2.0 * ME_PI * hz / (double)ME_SR;
    for (i = 0; i < n; ++i) {
        buf[i] = amp * (float)sin(ph);
        ph += inc;
        if (ph >= 2.0 * ME_PI)
            ph -= 2.0 * ME_PI;
    }
    if (phase != NULL)
        *phase = ph;
}

static double rms_of(const float* x, int n)
{
    double s = 0.0;
    int i;
    if (n <= 0)
        return 0.0;
    for (i = 0; i < n; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)n);
}

static double db_of(double r)
{
    return 20.0 * log10(r + 1e-12);
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i) {
        if (!isfinite(x[i]))
            return 0;
    }
    return 1;
}

static uint32_t hash_buf(const float* x, int n, uint32_t h)
{
    int i;
    for (i = 0; i < n; ++i) {
        uint32_t bits;
        memcpy(&bits, &x[i], sizeof(bits));
        h ^= bits;
        h *= 16777619u;
    }
    return h;
}

static PL_MidiInEvent mk_ev(int type, int note, int vel, int val, int off)
{
    PL_MidiInEvent e = {0};

    e.sampleOffset = off;
    e.type = type;
    e.channel = 1;
    e.note = note;
    e.velocity = vel;
    e.value = val;
    return e;
}

static double detect_freq_zc(const float* x, int n)
{
    int i, count = 0;
    double prev = 0.0, firstT = -1.0, lastT = -1.0;
    for (i = 0; i < n; ++i) {
        double cur = (double)x[i];
        if (prev < 0.0 && cur >= 0.0) {
            double frac = (-prev) / (cur - prev);
            double tt = ((double)(i - 1) + frac) / (double)ME_SR;
            if (firstT < 0.0)
                firstT = tt;
            lastT = tt;
            count++;
        }
        prev = cur;
    }
    if (count > 2 && lastT > firstT)
        return (double)(count - 1) / (lastT - firstT);
    return 0.0;
}

/* ------------------------------------------------------------------ */
/* M1: 16-Stimmen-Polyphonie, Allpass-Stabilitaet (8..15), Idle-Skip  */
/* ------------------------------------------------------------------ */
static void test_m1_16_voices(void)
{
    PL_ParamBlock b;
    PL_Instance* inst = pl_instance_create();
    PL_MidiInEvent ev[16] = {0};

    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_UiState ui;
    PL_InstanceAnalysisStats st0, st1;
    float inL[ME_BLK], inR[ME_BLK], outL[ME_BLK], outR[ME_BLK];
    const float* pin[2] = { inL, inR };
    float* pout[2] = { outL, outR };
    double ph = 0.0;
    int blk, v, no = 0;
    int finiteOk = 1;
    double peak = 0.0, steadyRms = 0.0;
    char d[256];

    init_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]   = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_PITCH_REFERENCE]= (float)PL_REF_FIXED_A4;
    b.value[PL_PARAM_FFT_SIZE]       = 0.0f;   /* 1024 */
    b.value[PL_PARAM_MAX_VOICES]     = 16.0f;
    b.value[PL_PARAM_DRY_WET]        = 100.0f;
    b.value[PL_PARAM_GLIDE_MS]       = 0.0f;
    b.value[PL_PARAM_SPREAD]         = 50.0f;

    pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 2, 2, &b);

    /* Idle-Check: 0 Noten gehalten -> alle 16 Stimmen uebersprungen. */
    memset(inL, 0, sizeof(inL));
    memset(inR, 0, sizeof(inR));
    pl_instance_analysis_stats(inst, &st0);
    pl_rt_guard_reset();
    for (blk = 0; blk < 10; ++blk) {
        pl_rt_guard_enter("M1 idle");
        pl_instance_begin_block(inst, &b);
        pl_instance_process(inst, pin, pout, 2, 2, ME_BLK, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();
    }
    pl_instance_analysis_stats(inst, &st1);
    {
        unsigned long long procD = st1.voicesProcessed - st0.voicesProcessed;
        unsigned long long skipD = st1.voicesSkippedIdle - st0.voicesSkippedIdle;
        int viol = pl_rt_guard_violation_count();
        snprintf(d, sizeof(d),
                 "Idle (10 Bloecke @ 16 Voices): processed=%llu (0), skipped=%llu (160), rt_viol=%d",
                 procD, skipD, viol);
        check(procD == 0ull && skipD == 160ull && viol == 0, "M1a", d);
    }

    /* 16 Noten gleichzeitig ausloesen und 1 Sekunde halten (inkl. Voices 8..15). */
    for (v = 0; v < 16; ++v)
        ev[v] = mk_ev(PL_MIDIIN_NOTE_ON, 48 + v, 100, 0, 0);

    pl_rt_guard_reset();
    for (blk = 0; blk < (ME_SR / ME_BLK); ++blk) {
        int i;
        gen_sine(inL, ME_BLK, 220.0, 0.35f, &ph);
        memcpy(inR, inL, sizeof(inL));
        pl_rt_guard_enter("M1 16 voices");
        pl_instance_begin_block(inst, &b);
        pl_instance_process(inst, pin, pout, 2, 2, ME_BLK,
                            (blk == 0) ? ev : NULL, (blk == 0) ? 16 : 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();

        if (!all_finite(outL, ME_BLK) || !all_finite(outR, ME_BLK))
            finiteOk = 0;
        for (i = 0; i < ME_BLK; ++i) {
            double aL = fabs((double)outL[i]);
            double aR = fabs((double)outR[i]);
            if (aL > peak) peak = aL;
            if (aR > peak) peak = aR;
        }
        if (blk >= (ME_SR / ME_BLK) - 20)
            steadyRms += rms_of(outL, ME_BLK) / 20.0;
    }

    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(inst, &ui);
    {
        int distinct = 1, a, c;
        for (a = 0; a < 16; ++a) {
            if (ui.voiceNote[a] != 48 + a || ui.voiceState[a] == PL_VOICE_IDLE)
                distinct = 0;
            for (c = a + 1; c < 16; ++c) {
                if (ui.voiceNote[a] == ui.voiceNote[c])
                    distinct = 0;
            }
        }
        int viol = pl_rt_guard_violation_count();
        snprintf(d, sizeof(d),
                 "activeVoices=%d (16), allNotesOk=%d, finite=%d, peak=%.4f, rms=%.4f, rt_viol=%d",
                 ui.activeVoices, distinct, finiteOk, peak, steadyRms, viol);
        check(ui.activeVoices == 16 && distinct && finiteOk
              && peak <= 1.05 && steadyRms > 1e-3 && viol == 0,
              "M1b", d);
    }

    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------ */
/* M2: Stufenlose Velocity-Tiefe (0 %, 50 %, 100 %)                   */
/* ------------------------------------------------------------------ */
static double render_note_rms(float velocityDepthPct, int vel, int* rtViolOut)
{
    PL_ParamBlock b;
    PL_Instance* inst = pl_instance_create();
    PL_MidiInEvent ev = mk_ev(PL_MIDIIN_NOTE_ON, 69, vel, 0, 0);
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    float inL[ME_BLK], outL[ME_BLK];
    const float* pin[1] = { inL };
    float* pout[1] = { outL };
    double ph = 0.0, sumSq = 0.0;
    int blk, cnt = 0, no = 0;
    const int totalBlocks = 180; /* ~480 ms */

    init_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
    b.value[PL_PARAM_VOICE_MIX]       = 0.0f; /* linear 1/N gain (no AGC) */
    b.value[PL_PARAM_FFT_SIZE]        = 0.0f; /* 1024 */
    b.value[PL_PARAM_MAX_VOICES]      = 4.0f;
    b.value[PL_PARAM_DRY_WET]         = 100.0f;
    b.value[PL_PARAM_GLIDE_MS]        = 0.0f;
    b.value[PL_PARAM_VELOCITY_DEPTH]  = velocityDepthPct;

    pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 1, 1, &b);
    pl_rt_guard_reset();
    for (blk = 0; blk < totalBlocks; ++blk) {
        int i;
        gen_sine(inL, ME_BLK, 440.0, 0.3f, &ph);
        pl_rt_guard_enter("M2 velocity");
        pl_instance_begin_block(inst, &b);
        pl_instance_process(inst, pin, pout, 1, 1, ME_BLK,
                            (blk == 0) ? &ev : NULL, (blk == 0) ? 1 : 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();
        if (blk >= 120) {
            for (i = 0; i < ME_BLK; ++i) {
                sumSq += (double)outL[i] * (double)outL[i];
                cnt++;
            }
        }
    }
    if (rtViolOut != NULL)
        *rtViolOut += pl_rt_guard_violation_count();
    pl_instance_destroy(&inst);
    return sqrt(sumSq / (double)(cnt > 0 ? cnt : 1));
}

static void test_m2_velocity_depth(void)
{
    int viol = 0;
    double r0_127   = render_note_rms(0.0f, 127, &viol);
    double r0_64    = render_note_rms(0.0f,  64, &viol);
    double r50_127  = render_note_rms(50.0f, 127, &viol);
    double r50_64   = render_note_rms(50.0f,  64, &viol);
    double r100_127 = render_note_rms(100.0f, 127, &viol);
    double r100_64  = render_note_rms(100.0f,  64, &viol);
    double r100_32  = render_note_rms(100.0f,  32, &viol);

    double diff0   = fabs(db_of(r0_64) - db_of(r0_127));
    double diff50  = db_of(r50_64) - db_of(r50_127);
    double diff100_64 = db_of(r100_64) - db_of(r100_127);
    double diff100_32 = db_of(r100_32) - db_of(r100_127);
    char d[256];

    snprintf(d, sizeof(d),
             "depth=0%% diff=%.3f dB (<0.05); depth=50%% vel64=%.2f dB (-4.06); "
             "depth=100%% vel64=%.2f dB (-11.91), vel32=%.2f dB (-23.95); rt_viol=%d",
             diff0, diff50, diff100_64, diff100_32, viol);
    check(diff0 < 0.05
          && fabs(diff50 - (-4.06)) < 0.5
          && fabs(diff100_64 - (-11.91)) < 0.8
          && fabs(diff100_32 - (-23.95)) < 0.8
          && viol == 0,
          "M2", d);
}

/* ------------------------------------------------------------------ */
/* M3: Organisches Mod-Wheel-Vibrato (CC1 + modDepthCents)            */
/* ------------------------------------------------------------------ */
static void test_m3_mod_wheel_vibrato(void)
{
    /* (a) PolyEngine direkt: 2-Voice-Akkord, CC1=127, modDepth=100 ct ->
     *     beide Stimmen schwingen ~+/-100 ct UND haben unterschiedliche LFO-Werte. */
    {
        PL_PolyEngine* eng = pl_poly_engine_create();
        float inL[ME_BLK], outL[ME_BLK];
        const float* pin[1] = { inL };
        float* pout[1] = { outL };
        double ph = 0.0;
        double minS0 = 99.0, maxS0 = -99.0;
        double minS1 = 99.0, maxS1 = -99.0;
        double maxDiff = 0.0;
        int blk, v0, v1;
        char d[256];

        pl_poly_engine_set_max_voices(eng, 4);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_set_glide_ms(eng, 80.0f);
        pl_poly_engine_set_mod_depth_cents(eng, 100.0f);
        pl_poly_engine_prepare(eng, (double)ME_SR, 1, ME_BLK);

        v0 = pl_poly_engine_note_on(eng, 69, 100); /* Soll-Basis: 1.0 */
        v1 = pl_poly_engine_note_on(eng, 69, 100); /* gleiche Basis -> Phasenversatz messbar */
        (void)v1;
        /* zweite Stimme auf Note 81 (+12 st), Vergleich der Abweichung vom Soll: */
        pl_poly_engine_note_off(eng, 69);
        pl_poly_engine_reset(eng);
        v0 = pl_poly_engine_note_on(eng, 69, 100);
        v1 = pl_poly_engine_note_on(eng, 81, 100);
        pl_poly_engine_set_mod_wheel(eng, 1.0f);

        pl_rt_guard_reset();
        for (blk = 0; blk < 200; ++blk) { /* ~533 ms (>= 2.5 Vibrato-Zyklen) */
            float f0, f1;
            double s0, s1;
            gen_sine(inL, ME_BLK, 440.0, 0.3f, &ph);
            pl_rt_guard_enter("M3 vibrato");
            pl_poly_engine_process(eng, pin, pout, 1, ME_BLK);
            pl_rt_guard_exit();

            if (blk >= 30) { /* nach 20-ms-ModWheel-Glaettung */
                f0 = pl_poly_engine_voice_smoothed_factor(eng, v0);
                f1 = pl_poly_engine_voice_smoothed_factor(eng, v1);
                s0 = 12.0 * log2((double)f0);        /* Abweichung von 0 st */
                s1 = 12.0 * log2((double)f1) - 12.0; /* Abweichung von +12 st */
                if (s0 < minS0) minS0 = s0;
                if (s0 > maxS0) maxS0 = s0;
                if (s1 < minS1) minS1 = s1;
                if (s1 > maxS1) maxS1 = s1;
                if (fabs(s0 - s1) > maxDiff) maxDiff = fabs(s0 - s1);
            }
        }
        {
            int viol = pl_rt_guard_violation_count();
            snprintf(d, sizeof(d),
                     "v0=[%+.3f,%+.3f] st, v1=[%+.3f,%+.3f] st, max|v0-v1|=%.3f st (>0.1), rt_viol=%d",
                     minS0, maxS0, minS1, maxS1, maxDiff, viol);
            check(minS0 <= -0.80 && maxS0 >= 0.80
                  && minS1 <= -0.80 && maxS1 >= 0.80
                  && maxDiff > 0.10 && viol == 0,
                  "M3a", d);
        }
        pl_poly_engine_destroy(&eng);
    }

    /* (b) Neutralitaet bei CC1=0 oder modDepthCents=0: bit-identisch zu Default. */
    {
        uint32_t hBase = 2166136261u, hZeroDepth = 2166136261u;
        int run;
        for (run = 0; run < 2; ++run) {
            PL_ParamBlock b;
            PL_Instance* inst = pl_instance_create();
            PL_MidiInEvent evs[2] = {0};

            PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
            float inL[ME_BLK], outL[ME_BLK];
            const float* pin[1] = { inL };
            float* pout[1] = { outL };
            double ph = 0.0;
            int blk, no = 0;
            uint32_t h = 2166136261u;

            init_defaults(&b);
            b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
            b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
            b.value[PL_PARAM_FFT_SIZE]        = 0.0f;
            b.value[PL_PARAM_DRY_WET]         = 100.0f;
            b.value[PL_PARAM_MOD_DEPTH_CENTS] = (run == 0) ? 50.0f : 0.0f;

            pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 1, 1, &b);
            evs[0] = mk_ev(PL_MIDIIN_NOTE_ON, 69, 100, 0, 0);
            evs[1] = mk_ev(PL_MIDIIN_MOD_WHEEL, 0, 0, (run == 0) ? 0 : 127, 0);

            for (blk = 0; blk < 40; ++blk) {
                gen_sine(inL, ME_BLK, 440.0, 0.3f, &ph);
                pl_instance_begin_block(inst, &b);
                pl_instance_process(inst, pin, pout, 1, 1, ME_BLK,
                                    (blk == 0) ? evs : NULL, (blk == 0) ? 2 : 0,
                                    oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
                h = hash_buf(outL, ME_BLK, h);
            }
            if (run == 0) hBase = h;
            else          hZeroDepth = h;
            pl_instance_destroy(&inst);
        }
        {
            char d[180];
            snprintf(d, sizeof(d), "hash(CC1=0)=0x%08x vs hash(depth=0,CC1=127)=0x%08x",
                     hBase, hZeroDepth);
            check(hBase == hZeroDepth, "M3b", d);
        }
    }

    /* (c) Alle 4 Motoren (Vocoder, PSOLA, PSYNC, WSOLA) mit CC1=127. */
    {
        int m, okAll = 1;
        char d[256];
        int pos = 0;
        for (m = PL_VOICE_MOTOR_VOCODER; m <= PL_VOICE_MOTOR_WSOLA; ++m) {
            PL_PolyEngine* eng = pl_poly_engine_create();
            float inL[ME_BLK], outL[ME_BLK];
            const float* pin[1] = { inL };
            float* pout[1] = { outL };
            double ph = 0.0, minS = 99.0, maxS = -99.0;
            int blk, v, fin = 1;

            pl_poly_engine_set_motor(eng, m);
            pl_poly_engine_set_max_voices(eng, 2);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
            pl_poly_engine_set_fixed_reference_note(eng, 69);
            pl_poly_engine_set_dry_wet(eng, 1.0f);
            pl_poly_engine_set_mod_depth_cents(eng, 100.0f);
            pl_poly_engine_prepare(eng, (double)ME_SR, 1, ME_BLK);
            pl_poly_engine_set_detected_f0(eng, 220.0f, 1);

            v = pl_poly_engine_note_on(eng, 69, 100);
            pl_poly_engine_set_mod_wheel(eng, 1.0f);
            for (blk = 0; blk < 160; ++blk) {
                gen_sine(inL, ME_BLK, 220.0, 0.3f, &ph);
                pl_poly_engine_process(eng, pin, pout, 1, ME_BLK);
                if (!all_finite(outL, ME_BLK))
                    fin = 0;
                if (blk >= 30) {
                    double s = 12.0 * log2((double)pl_poly_engine_voice_smoothed_factor(eng, v));
                    if (s < minS) minS = s;
                    if (s > maxS) maxS = s;
                }
            }
            if (!fin || minS > -0.70 || maxS < 0.70)
                okAll = 0;
            pos += snprintf(d + pos, sizeof(d) - (size_t)pos,
                            "m%d:[%+.2f,%+.2f] ", m, minS, maxS);
            pl_poly_engine_destroy(&eng);
        }
        check(okAll, "M3c", d);
    }
}

/* ------------------------------------------------------------------ */
/* M4: Aftertouch (Aus, Lautstaerke, Vibrato — Channel & Poly)        */
/* ------------------------------------------------------------------ */
static void test_m4_aftertouch(void)
{
    /* M4a: Modus Aus (0) -> Pressure 127 ist bit-identisch zu Pressure 0. */
    {
        uint32_t h0 = 0, h127 = 0;
        int run;
        for (run = 0; run < 2; ++run) {
            PL_ParamBlock b;
            PL_Instance* inst = pl_instance_create();
            PL_MidiInEvent evs[3] = {0};

            PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
            float inL[ME_BLK], outL[ME_BLK];
            const float* pin[1] = { inL };
            float* pout[1] = { outL };
            double ph = 0.0;
            int blk, no = 0;
            uint32_t h = 2166136261u;

            init_defaults(&b);
            b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
            b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
            b.value[PL_PARAM_FFT_SIZE]        = 0.0f;
            b.value[PL_PARAM_AFTERTOUCH_MODE] = (float)PL_AFTERTOUCH_OFF;

            pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 1, 1, &b);
            evs[0] = mk_ev(PL_MIDIIN_NOTE_ON, 69, 64, 0, 0);
            evs[1] = mk_ev(PL_MIDIIN_CHANNEL_PRESSURE, 0, 0, (run == 0) ? 0 : 127, 0);
            evs[2] = mk_ev(PL_MIDIIN_POLY_AFTERTOUCH, 69, 0, (run == 0) ? 0 : 127, 0);

            for (blk = 0; blk < 40; ++blk) {
                gen_sine(inL, ME_BLK, 440.0, 0.3f, &ph);
                pl_instance_begin_block(inst, &b);
                pl_instance_process(inst, pin, pout, 1, 1, ME_BLK,
                                    (blk == 0) ? evs : NULL, (blk == 0) ? 3 : 0,
                                    oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
                h = hash_buf(outL, ME_BLK, h);
            }
            if (run == 0) h0 = h;
            else          h127 = h;
            pl_instance_destroy(&inst);
        }
        {
            char d[160];
            snprintf(d, sizeof(d), "Aus: hash(0)=0x%08x vs hash(127)=0x%08x", h0, h127);
            check(h0 == h127, "M4a", d);
        }
    }

    /* M4b: Lautstaerke (1) — Poly Aftertouch schwillt nur getroffene Note +
     *      Channel Pressure schwillt alle + klickfrei. */
    {
        PL_ParamBlock b;
        PL_Instance* inst = pl_instance_create();
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        float inL[ME_BLK], inR[ME_BLK], outL[ME_BLK], outR[ME_BLK];
        const float* pin[2] = { inL, inR };
        float* pout[2] = { outL, outR };
        double ph = 0.0;
        double rmsLBefore = 0.0, rmsRBefore = 0.0;
        double rmsLPoly = 0.0, rmsRPoly = 0.0;
        double rmsRChan = 0.0, maxJump = 0.0, prevL = 0.0;
        int blk, no = 0;
        char d[256];

        init_defaults(&b);
        b.value[PL_PARAM_ENGINE_MOTOR]    = 0.0f; /* Phase Vocoder */
        b.value[PL_PARAM_FORMANT_MODE]    = 0.0f; /* Off */
        b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
        b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
        b.value[PL_PARAM_VOICE_MIX]       = 0.0f; /* linear 1/N gain (no AGC) */
        b.value[PL_PARAM_FFT_SIZE]        = 0.0f;
        b.value[PL_PARAM_MAX_VOICES]      = 4.0f;
        b.value[PL_PARAM_DRY_WET]         = 100.0f;
        b.value[PL_PARAM_GLIDE_MS]        = 0.0f;
        b.value[PL_PARAM_SPREAD]          = 100.0f; /* tiefste Note links, hoechste rechts */
        b.value[PL_PARAM_VELOCITY_DEPTH]  = 100.0f;
        b.value[PL_PARAM_AFTERTOUCH_MODE] = (float)PL_AFTERTOUCH_VOLUME;

        pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 2, 2, &b);

        /* Zwei leise Noten (vel=64): Note 69 (links) und Note 70 (rechts).
         * Beide liegen nahe Faktor 1.0, sodass keine Vocoder-Oktav-Schwebung
         * die Pegelmessung verfaelscht. */
        {
            PL_MidiInEvent evs[2] = {0};

            evs[0] = mk_ev(PL_MIDIIN_NOTE_ON, 69, 64, 0, 0);
            evs[1] = mk_ev(PL_MIDIIN_NOTE_ON, 70, 64, 0, 0);
            pl_rt_guard_reset();
            for (blk = 0; blk < 300; ++blk) {
                PL_MidiInEvent ev = {0};

                int nev = 0;
                int i;
                gen_sine(inL, ME_BLK, 440.0, 0.25f, &ph);
                memcpy(inR, inL, sizeof(inL));

                if (blk == 120) {
                    /* Poly Aftertouch NUR auf Note 69 (links)! */
                    ev = mk_ev(PL_MIDIIN_POLY_AFTERTOUCH, 69, 0, 127, 0);
                    nev = 1;
                } else if (blk == 210) {
                    /* Channel Pressure 127 -> schwillt auch Note 70 (rechts)! */
                    ev = mk_ev(PL_MIDIIN_CHANNEL_PRESSURE, 0, 0, 127, 0);
                    nev = 1;
                }

                pl_rt_guard_enter("M4 volume");
                pl_instance_begin_block(inst, &b);
                pl_instance_process(inst, pin, pout, 2, 2, ME_BLK,
                                    (blk == 0) ? evs : (nev ? &ev : NULL),
                                    (blk == 0) ? 2 : nev,
                                    oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
                pl_rt_guard_exit();

                for (i = 0; i < ME_BLK; ++i) {
                    double jp = fabs((double)outL[i] - prevL);
                    if (blk > 20 && jp > maxJump)
                        maxJump = jp;
                    prevL = (double)outL[i];
                }
                if (blk >= 95 && blk < 115) {
                    rmsLBefore += rms_of(outL, ME_BLK) / 20.0;
                    rmsRBefore += rms_of(outR, ME_BLK) / 20.0;
                } else if (blk >= 185 && blk < 205) {
                    rmsLPoly += rms_of(outL, ME_BLK) / 20.0;
                    rmsRPoly += rms_of(outR, ME_BLK) / 20.0;
                } else if (blk >= 275 && blk < 295) {
                    rmsRChan += rms_of(outR, ME_BLK) / 20.0;
                }
            }
        }
        {
            double gainL = db_of(rmsLPoly) - db_of(rmsLBefore);
            double gainR = db_of(rmsRPoly) - db_of(rmsRBefore);
            double gainRCh = db_of(rmsRChan) - db_of(rmsRBefore);
            int viol = pl_rt_guard_violation_count();
            snprintf(d, sizeof(d),
                     "PolyAT(69): L %+.2f dB (+10..+16.5), R %+.2f dB (<1); "
                     "ChPress: R %+.2f dB (+10..+16); maxJump=%.3f, rt_viol=%d",
                     gainL, gainR, gainRCh, maxJump, viol);
            check(gainL > 10.0 && gainL < 16.5
                  && fabs(gainR) < 1.0
                  && gainRCh > 10.0 && gainRCh < 16.5
                  && maxJump < 0.25 && viol == 0,
                  "M4b", d);
        }
        pl_instance_destroy(&inst);
    }

    /* M4c: Vibrato (2) — Channel Pressure & Poly Aftertouch mit CC1=0. */
    {
        PL_PolyEngine* eng = pl_poly_engine_create();
        float inL[ME_BLK], outL[ME_BLK];
        const float* pin[1] = { inL };
        float* pout[1] = { outL };
        double ph = 0.0, minS = 99.0, maxS = -99.0;
        int blk, v;
        char d[200];

        pl_poly_engine_set_max_voices(eng, 2);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_set_mod_depth_cents(eng, 100.0f);
        pl_poly_engine_set_aftertouch_mode(eng, PL_AFTERTOUCH_VIBRATO);
        pl_poly_engine_prepare(eng, (double)ME_SR, 1, ME_BLK);

        v = pl_poly_engine_note_on(eng, 69, 100);
        pl_poly_engine_set_mod_wheel(eng, 0.0f);
        pl_poly_engine_set_poly_aftertouch(eng, 69, 1.0f);

        for (blk = 0; blk < 180; ++blk) {
            gen_sine(inL, ME_BLK, 440.0, 0.3f, &ph);
            pl_poly_engine_process(eng, pin, pout, 1, ME_BLK);
            if (blk >= 30) {
                double s = 12.0 * log2((double)pl_poly_engine_voice_smoothed_factor(eng, v));
                if (s < minS) minS = s;
                if (s > maxS) maxS = s;
            }
        }
        snprintf(d, sizeof(d), "AT Vibrato (CC1=0): swing=[%+.3f, %+.3f] st", minS, maxS);
        check(minS <= -0.80 && maxS >= 0.80, "M4c", d);
        pl_poly_engine_destroy(&eng);
    }
}

/* ------------------------------------------------------------------ */
/* M5: Unabhaengiges pitchWheelRange in ALLEN 4 Modi                  */
/* ------------------------------------------------------------------ */
static double measure_mode_pitch_factor(int pitchSource, int pitchWheelRange,
                                        int bendRangeOut, float pitchSemis,
                                        int bend14, int* rtViolOut)
{
    PL_ParamBlock b;
    PL_Instance* inst = pl_instance_create();
    PL_MidiInEvent evs[2] = {0};

    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    float inL[ME_BLK], inR[ME_BLK], outL[ME_BLK], outR[ME_BLK];
    const float* pin[2] = { inL, inR };
    float* pout[2] = { outL, outR };
    float* tail = (float*)calloc(16384, sizeof(float));
    double ph1 = 0.0, ph2 = 0.0, factor = 0.0;
    int blk, nev = 0, tailPos = 0, no = 0;

    init_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]      = (float)pitchSource;
    b.value[PL_PARAM_PITCH_REFERENCE]   = (float)PL_REF_FIXED_A4;
    b.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
    b.value[PL_PARAM_FFT_SIZE]          = 0.0f; /* 1024 */
    b.value[PL_PARAM_DRY_WET]           = 100.0f;
    b.value[PL_PARAM_GLIDE_MS]          = 0.0f;
    b.value[PL_PARAM_PITCH_SEMITONES]   = pitchSemis;
    b.value[PL_PARAM_PITCH_WHEEL_RANGE] = (float)pitchWheelRange;
    b.value[PL_PARAM_BEND_RANGE]        = (float)bendRangeOut;

    pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 2, 2, &b);

    if (pitchSource == PL_SRC_MIDI_MONO || pitchSource == PL_SRC_MIDI_POLY)
        evs[nev++] = mk_ev(PL_MIDIIN_NOTE_ON, 69, 100, 0, 0);
    evs[nev++] = mk_ev(PL_MIDIIN_PITCH_BEND, 0, 0, bend14, 0);

    pl_rt_guard_reset();
    for (blk = 0; blk < 280; ++blk) { /* ~747 ms */
        gen_sine(inL, ME_BLK, 220.0, 0.35f, &ph1);
        if (pitchSource == PL_SRC_REFERENCE)
            gen_sine(inR, ME_BLK, 220.0, 0.35f, &ph2); /* ref ratio 1.0 */
        else
            memcpy(inR, inL, sizeof(inL));

        pl_rt_guard_enter("M5 pitchwheel");
        pl_instance_begin_block(inst, &b);
        pl_instance_process(inst, pin, pout, 2, 2, ME_BLK,
                            (blk == 0) ? evs : NULL, (blk == 0) ? nev : 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();

        if (blk >= 152 && tailPos + ME_BLK <= 16384) {
            memcpy(tail + tailPos, outL, ME_BLK * sizeof(float));
            tailPos += ME_BLK;
        }
    }
    if (rtViolOut != NULL)
        *rtViolOut += pl_rt_guard_violation_count();

    {
        double fOut = detect_freq_zc(tail, tailPos);
        factor = fOut / 220.0;
    }
    free(tail);
    pl_instance_destroy(&inst);
    return factor;
}

static void test_m5_pitch_wheel_all_modes(void)
{
    int viol = 0;
    /* 1. pitchWheelRange == 0 -> Bend 16383 hat in ALLEN 4 Modi 0 Wirkung. */
    double fFree0 = measure_mode_pitch_factor(PL_SRC_FREE,      0, 12, 0.0f, 16383, &viol);
    double fRef0  = measure_mode_pitch_factor(PL_SRC_REFERENCE, 0, 12, 0.0f, 16383, &viol);
    double fMono0 = measure_mode_pitch_factor(PL_SRC_MIDI_MONO, 0, 12, 0.0f, 16383, &viol);
    double fPoly0 = measure_mode_pitch_factor(PL_SRC_MIDI_POLY, 0, 12, 0.0f, 16383, &viol);
    char d[280];

    snprintf(d, sizeof(d),
             "range=0 (bendOut=12): FREE=%.4f REF=%.4f MONO=%.4f POLY=%.4f (Soll ~1.000)",
             fFree0, fRef0, fMono0, fPoly0);
    check(fabs(fFree0 - 1.0) < 0.02 && fabs(fRef0 - 1.0) < 0.02
          && fabs(fMono0 - 1.0) < 0.02 && fabs(fPoly0 - 1.0) < 0.02,
          "M5a", d);

    /* 2. pitchWheelRange = 7 + pitchSemitones = +5 -> Bend 16383 = +12 st (2.0x)
     *    in ALLEN 4 Modi! */
    {
        double fFree12 = measure_mode_pitch_factor(PL_SRC_FREE,      7, 2, 5.0f, 16383, &viol);
        double fRef12  = measure_mode_pitch_factor(PL_SRC_REFERENCE, 7, 2, 5.0f, 16383, &viol);
        double fMono12 = measure_mode_pitch_factor(PL_SRC_MIDI_MONO, 7, 2, 5.0f, 16383, &viol);
        double fPoly12 = measure_mode_pitch_factor(PL_SRC_MIDI_POLY, 7, 2, 5.0f, 16383, &viol);
        snprintf(d, sizeof(d),
                 "range=7, +5st, bend=16383: FREE=%.4f REF=%.4f MONO=%.4f POLY=%.4f (Soll ~2.000)",
                 fFree12, fRef12, fMono12, fPoly12);
        check(fabs(fFree12 - 2.0) < 0.03 && fabs(fRef12 - 2.0) < 0.03
              && fabs(fMono12 - 2.0) < 0.03 && fabs(fPoly12 - 2.0) < 0.03,
              "M5b", d);
    }

    /* 3. bendRange (MIDI Out) 2 vs 12 aendert eingehenden Pitch-Wheel NICHT. */
    {
        double fB2  = measure_mode_pitch_factor(PL_SRC_MIDI_POLY, 2,  2, 0.0f, 16383, &viol);
        double fB12 = measure_mode_pitch_factor(PL_SRC_MIDI_POLY, 2, 12, 0.0f, 16383, &viol);
        double want = pow(2.0, 2.0 / 12.0);
        snprintf(d, sizeof(d),
                 "pwRange=2, bendRangeOut 2->%.4f vs 12->%.4f (Soll %.4f), rt_viol=%d",
                 fB2, fB12, want, viol);
        check(fabs(fB2 - want) < 0.02 && fabs(fB12 - want) < 0.02
              && fabs(fB2 - fB12) < 0.01 && viol == 0,
              "M5c", d);
    }
}

/* ------------------------------------------------------------------ */
/* M6: 16-Stimmen-Stresstest + alle Event-Typen + RT-Guard            */
/* ------------------------------------------------------------------ */
static void test_m6_rt_guard_stress(void)
{
    PL_ParamBlock b;
    PL_Instance* inst = pl_instance_create();
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    float inL[ME_BLK], inR[ME_BLK], outL[ME_BLK], outR[ME_BLK];
    const float* pin[2] = { inL, inR };
    float* pout[2] = { outL, outR };
    double ph = 0.0;
    int blk, no = 0, fin = 1;
    char d[200];

    init_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]      = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_PITCH_REFERENCE]   = (float)PL_REF_FIXED_A4;
    b.value[PL_PARAM_FFT_SIZE]          = 0.0f;
    b.value[PL_PARAM_MAX_VOICES]        = 16.0f;
    b.value[PL_PARAM_VELOCITY_DEPTH]    = 80.0f;
    b.value[PL_PARAM_MOD_DEPTH_CENTS]   = 100.0f;
    b.value[PL_PARAM_AFTERTOUCH_MODE]   = (float)PL_AFTERTOUCH_VIBRATO;
    b.value[PL_PARAM_PITCH_WHEEL_RANGE] = 12.0f;

    pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 2, 2, &b);

    pl_rt_guard_reset();
    for (blk = 0; blk < 120; ++blk) {
        PL_MidiInEvent evs[24] = {0};

        int nev = 0;
        gen_sine(inL, ME_BLK, 220.0, 0.3f, &ph);
        memcpy(inR, inL, sizeof(inL));

        if (blk == 0) {
            int k;
            for (k = 0; k < 16; ++k)
                evs[nev++] = mk_ev(PL_MIDIIN_NOTE_ON, 48 + k, 40 + k * 5, 0, k * 4);
        } else if (blk == 20) {
            evs[nev++] = mk_ev(PL_MIDIIN_MOD_WHEEL, 0, 0, 100, 10);
            evs[nev++] = mk_ev(PL_MIDIIN_CHANNEL_PRESSURE, 0, 0, 90, 20);
            evs[nev++] = mk_ev(PL_MIDIIN_POLY_AFTERTOUCH, 52, 0, 127, 30);
            evs[nev++] = mk_ev(PL_MIDIIN_PITCH_BEND, 0, 0, 12000, 40);
            evs[nev++] = mk_ev(PL_MIDIIN_SUSTAIN, 0, 0, 127, 50);
        } else if (blk == 60) {
            evs[nev++] = mk_ev(PL_MIDIIN_NOTE_OFF, 48, 0, 0, 0);
            evs[nev++] = mk_ev(PL_MIDIIN_NOTE_OFF, 52, 0, 0, 10);
            evs[nev++] = mk_ev(PL_MIDIIN_SUSTAIN, 0, 0, 0, 20);
            evs[nev++] = mk_ev(PL_MIDIIN_PITCH_BEND, 0, 0, 8192, 30);
        }

        pl_rt_guard_enter("M6 stress");
        pl_instance_begin_block(inst, &b);
        pl_instance_process(inst, pin, pout, 2, 2, ME_BLK,
                            nev ? evs : NULL, nev,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();

        if (!all_finite(outL, ME_BLK) || !all_finite(outR, ME_BLK))
            fin = 0;
    }
    {
        int viol = pl_rt_guard_violation_count();
        int mech = pl_rt_guard_mechanism_available();
        snprintf(d, sizeof(d),
                 "16 Voices + all MIDI events: finite=%d, rt_viol=%d, mech=%s (%d)",
                 fin, viol, pl_rt_guard_mechanism_name(), mech);
        check(fin && viol == 0, "M6", d);
    }

    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------ */
/* Paket F.1a: CC1 Mod-Wheel Persistenz nach Stille / All-Notes-Off / Swap */
/* ------------------------------------------------------------------ */
static double measure_vibrato_pp_cents(const float* buf, int start, int len,
                                       double baseHz)
{
    const int win = 2400; /* 50 ms (~1/4 LFO-Zyklus bei 5,5 Hz) */
    const int step = 480;
    double minC = 1e9, maxC = -1e9;
    int p;
    for (p = start; p + win <= start + len; p += step) {
        double f = detect_freq_zc(buf + p, win);
        if (f > baseHz * 0.7 && f < baseHz * 1.4) {
            double c = 1200.0 * log2(f / baseHz);
            if (c < minC) minC = c;
            if (c > maxC) maxC = c;
        }
    }
    return (maxC > minC) ? (maxC - minC) : 0.0;
}

static void test_m_cc1_persistence(void)
{
    /* (1) CC1 vor Stille/Untonalem bleibt nach Stille erhalten (Instance) */
    {
        PL_ParamBlock b;
        PL_Instance* inst = pl_instance_create();
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        const int nTotal = (int)(1.25 * ME_SR);
        float* in  = (float*)calloc((size_t)nTotal, sizeof(float));
        float* out = (float*)calloc((size_t)nTotal, sizeof(float));
        double ph = 0.0, ppBefore, ppAfter;
        int pos, no = 0;
        char d[160];

        /* 0.00..0.40s Ton 185 Hz, 0.40..0.65s Stille (unvoiced), 0.65..1.25s Ton 185 Hz */
        gen_sine(in, (int)(0.40 * ME_SR), 185.0, 0.3f, &ph);
        ph = 0.0;
        gen_sine(in + (int)(0.65 * ME_SR), nTotal - (int)(0.65 * ME_SR), 185.0, 0.3f, &ph);

        init_defaults(&b);
        b.value[PL_PARAM_PITCH_SOURCE]         = (float)PL_SRC_MIDI_POLY;
        b.value[PL_PARAM_PITCH_REFERENCE]      = (float)PL_REF_SNAP_TO_NOTE;
        b.value[PL_PARAM_HARMONY_TRACK]        = 0.0f; /* Pitch Snap = 0 % */
        b.value[PL_PARAM_FFT_SIZE]             = 0.0f; /* 1024 */
        b.value[PL_PARAM_MOD_DEPTH_CENTS]      = 100.0f;
        pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 1, 1, &b);

        for (pos = 0; pos + ME_BLK <= nTotal; pos += ME_BLK) {
            PL_MidiInEvent evs[2] = {0};

            int nev = 0;
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            if (pos == 0) {
                evs[nev++] = mk_ev(PL_MIDIIN_MOD_WHEEL, 0, 0, 127, 0);
                evs[nev++] = mk_ev(PL_MIDIIN_NOTE_ON, 69, 100, 0, 0);
            }
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 1, 1, ME_BLK,
                                nev ? evs : NULL, nev,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        }
        ppBefore = measure_vibrato_pp_cents(out, (int)(0.12 * ME_SR), (int)(0.25 * ME_SR), 440.0);
        ppAfter  = measure_vibrato_pp_cents(out, (int)(0.80 * ME_SR), (int)(0.40 * ME_SR), 440.0);
        snprintf(d, sizeof(d), "before=%.1f ct pp afterSilence=%.1f ct pp (>=100)",
                 ppBefore, ppAfter);
        check(all_finite(out, nTotal) && ppBefore > 100.0 && ppAfter > 100.0,
              "M-CC1-Silence", d);
        free(in);
        free(out);
        pl_instance_destroy(&inst);
    }

    /* (2) CC1 bleibt ueber All-Notes-Off + Note-Off hinweg erhalten */
    {
        PL_ParamBlock b;
        PL_Instance* inst = pl_instance_create();
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        const int nTotal = (int)(1.25 * ME_SR);
        float* in  = (float*)calloc((size_t)nTotal, sizeof(float));
        float* out = (float*)calloc((size_t)nTotal, sizeof(float));
        double ph = 0.0, ppAfter;
        int pos, no = 0;
        char d[160];

        gen_sine(in, nTotal, 185.0, 0.3f, &ph);
        init_defaults(&b);
        b.value[PL_PARAM_PITCH_SOURCE]         = (float)PL_SRC_MIDI_POLY;
        b.value[PL_PARAM_PITCH_REFERENCE]      = (float)PL_REF_FIXED_A4;
        b.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
        b.value[PL_PARAM_FFT_SIZE]             = 0.0f;
        b.value[PL_PARAM_MOD_DEPTH_CENTS]      = 100.0f;
        pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 1, 1, &b);

        for (pos = 0; pos + ME_BLK <= nTotal; pos += ME_BLK) {
            PL_MidiInEvent evs[2] = {0};

            int nev = 0;
            int blk = pos / ME_BLK;
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            if (blk == 0) {
                evs[nev++] = mk_ev(PL_MIDIIN_MOD_WHEEL, 0, 0, 127, 0);
                evs[nev++] = mk_ev(PL_MIDIIN_NOTE_ON, 69, 100, 0, 0);
            } else if (blk == 120) {
                evs[nev++] = mk_ev(PL_MIDIIN_ALL_NOTES_OFF, 0, 0, 0, 0);
            } else if (blk == 160) {
                evs[nev++] = mk_ev(PL_MIDIIN_NOTE_ON, 69, 100, 0, 0);
            }
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 1, 1, ME_BLK,
                                nev ? evs : NULL, nev,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        }
        ppAfter = measure_vibrato_pp_cents(out, (int)(0.58 * ME_SR), (int)(0.55 * ME_SR), 185.0);
        snprintf(d, sizeof(d), "after AllNotesOff+NoteOn=%.1f ct pp (>=100)", ppAfter);
        check(all_finite(out, nTotal) && ppAfter > 100.0, "M-CC1-NotesOff", d);
        free(in);
        free(out);
        pl_instance_destroy(&inst);
    }

    /* (3) CC1 bleibt ueber pl_poly_swap_reset() hinweg erhalten */
    {
        PL_PolySwap* sw = pl_poly_swap_create();
        const int nRun = (int)(0.60 * ME_SR);
        float* in  = (float*)calloc((size_t)nRun, sizeof(float));
        float* out = (float*)calloc((size_t)nRun, sizeof(float));
        double ph = 0.0, ppAfter;
        int pos;
        char d[160];

        gen_sine(in, nRun, 220.0, 0.3f, &ph);
        pl_poly_swap_prepare(sw, (double)ME_SR, 1, ME_BLK, 1024, 4, 4);
        pl_poly_swap_set_enabled(sw, 1);
        pl_poly_swap_set_reference(sw, PL_POLY_REF_FIXED_A4);
        pl_poly_swap_set_fixed_reference_note(sw, 69);
        pl_poly_swap_set_dry_wet(sw, 1.0f);
        pl_poly_swap_set_mod_depth_cents(sw, 100.0f);
        pl_poly_swap_set_mod_wheel(sw, 1.0f);
        pl_poly_swap_reset(sw);
        pl_poly_swap_note_on(sw, 69, 100);

        for (pos = 0; pos + ME_BLK <= nRun; pos += ME_BLK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_poly_swap_process(sw, pin, pout, 1, ME_BLK);
        }
        ppAfter = measure_vibrato_pp_cents(out, (int)(0.10 * ME_SR), (int)(0.45 * ME_SR), 220.0);
        snprintf(d, sizeof(d), "after pl_poly_swap_reset=%.1f ct pp (>=100)", ppAfter);
        check(all_finite(out, nRun) && ppAfter > 100.0, "M-CC1-SwapReset", d);
        free(in);
        free(out);
        pl_poly_swap_destroy(&sw);
    }
}

/* ------------------------------------------------------------------ */
/* WP-118: Unified Pitch Snap / Pitch Pull / Chromatic Hysteresis     */
/* ------------------------------------------------------------------ */

static PL_PolyEngine* unif_make_engine(int mono, int refMode,
                                       float snapPct, float pullSec)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    int voices = mono ? 1 : 4;
    if (e == NULL)
        return NULL;
    /* 1024 / 8 = 128-Sample-Hop -> ein Analyse-Frame je Testblock, damit
     * die Faktor-Telemetrie blockgenau ist. */
    pl_poly_engine_set_fft_size(e, 1024, 8);
    pl_poly_engine_set_max_voices(e, voices);
    if (mono)
        pl_poly_engine_set_voice_ceiling(e, 1);
    pl_poly_engine_set_mix_mode(e, PL_MIX_SUM_1_OVER_N);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_set_glide_ms(e, 0.0f);
    pl_poly_engine_set_reference(e, refMode);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_fixed_reference_note(e, 69);
    pl_poly_engine_set_pitch_snap(e, snapPct);
    pl_poly_engine_set_pitch_pull(e, pullSec);
    pl_poly_engine_prepare(e, (double)ME_SR, 1, ME_BLK);
    return e;
}

/* Ein Block: Detektor-f0 setzen und verarbeiten; Rueckgabe = aktueller
 * Stimmen-Faktor (blockgenau, da Glide = 0 und Hop == Blockgroesse). */
static float unif_step(PL_PolyEngine* e, double inMidi, int voiced,
                       double* phase)
{
    float in[ME_BLK], out[ME_BLK];
    const float* pin[1] = { in };
    float* pout[1] = { out };
    double f0 = voiced ? 440.0 * exp2((inMidi - 69.0) / 12.0) : 0.0;
    if (voiced)
        gen_sine(in, ME_BLK, f0, 0.25f, phase);
    else
        memset(in, 0, sizeof(in));
    pl_poly_engine_set_detected_f0(e, (float)f0, voiced ? 1 : 0);
    pl_poly_engine_process(e, pin, pout, 1, ME_BLK);
    return pl_poly_engine_voice_factor(e, 0);
}

static double unif_out_midi(float factor, double inMidi)
{
    if (!isfinite(factor) || factor <= 0.0f)
        return inMidi;
    return inMidi + 12.0 * log2((double)factor);
}

/* UNIF1: Continuous Pitch Snap (0/50/100 %) in MIDI Mono & MIDI Poly. */
static double unif1_cents(int mono, int refMode, float snapPct, float pullSec)
{
    const double inMidi = 60.3; /* C4 + 30 ct */
    double ph = 0.0;
    PL_PolyEngine* e = unif_make_engine(mono, refMode, snapPct, pullSec);
    float factor = 1.0f;
    double outMidi;
    int blk;
    if (e == NULL)
        return 99999.0;
    pl_poly_engine_note_on(e, 64, 100); /* MIDI E4 */
    for (blk = 0; blk < 24; ++blk)
        factor = unif_step(e, inMidi, 1, &ph);
    outMidi = unif_out_midi(factor, inMidi);
    pl_poly_engine_destroy(&e);
    return (outMidi - 64.0) * 100.0;
}

static void test_unif1_pitch_snap(void)
{
    double m100p = unif1_cents(0, PL_POLY_REF_SNAP_TO_NOTE, 100.0f, 0.0f);
    double m50p  = unif1_cents(0, PL_POLY_REF_SNAP_TO_NOTE, 50.0f, 0.0f);
    double m0p   = unif1_cents(0, PL_POLY_REF_SNAP_TO_NOTE, 0.0f, 0.0f);
    double m100m = unif1_cents(1, PL_POLY_REF_SNAP_TO_NOTE, 100.0f, 0.0f);
    double m50m  = unif1_cents(1, PL_POLY_REF_SNAP_TO_NOTE, 50.0f, 0.0f);
    double m0m   = unif1_cents(1, PL_POLY_REF_SNAP_TO_NOTE, 0.0f, 0.0f);
    double fixedA = unif1_cents(0, PL_POLY_REF_FIXED_A4, 0.0f, 4.0f);
    double fixedB = unif1_cents(0, PL_POLY_REF_FIXED_A4, 100.0f, 0.0f);
    double expFixedCt = (60.3 - 5.0 - 64.0) * 100.0;
    char d[280];

    snprintf(d, sizeof(d),
             "Poly 100/50/0%%: %+.2f/%+.2f/%+.2f ct; Mono: %+.2f/%+.2f/%+.2f ct "
             "(Soll 0/15/30)", m100p, m50p, m0p, m100m, m50m, m0m);
    check(fabs(m100p) < 1.0 && fabs(m50p - 15.0) < 1.0
          && fabs(m0p - 30.0) < 1.0
          && fabs(m100m) < 1.0 && fabs(m50m - 15.0) < 1.0
          && fabs(m0m - 30.0) < 1.0, "UNIF1a", d);

    snprintf(d, sizeof(d),
             "Fixed Root snap0+pull4=%+.2f ct vs snap100=%+.2f ct (Soll %+.2f)",
             fixedA, fixedB, expFixedCt);
    check(fabs(fixedA - expFixedCt) < 0.5 && fabs(fixedB - expFixedCt) < 0.5
          && fabs(fixedA - fixedB) < 0.01, "UNIF1b", d);
}

/* UNIF2: +-0.65 st chromatic hysteresis + 28 ms step debounce (Snap 0 %). */
static void test_unif2_hysteresis(void)
{
    PL_PolyEngine* e;
    double ph = 0.0;
    float factor = 1.0f;
    char d[260];

    /* (a) 5.5 Hz, +-55 ct vibrato um C4+5 ct: Ref darf nie kippen. */
    {
        double maxJump = 0.0, maxErr = 0.0, prevOut = 0.0;
        const int nBlocks = (ME_SR + ME_BLK - 1) / ME_BLK; /* 1 s */
        int blk;
        e = unif_make_engine(0, PL_POLY_REF_SNAP_TO_NOTE, 0.0f, 0.0f);
        pl_poly_engine_note_on(e, 64, 100);
        for (blk = 0; blk < nBlocks; ++blk) {
            const double t = (double)(blk * ME_BLK) / (double)ME_SR;
            const double inMidi = 60.05
                + 0.55 * sin(2.0 * ME_PI * 5.5 * t);
            double outMidi, refOut;
            factor = unif_step(e, inMidi, 1, &ph);
            outMidi = unif_out_midi(factor, inMidi);
            refOut = 64.0 + (inMidi - 60.0);
            if (blk > 0 && fabs(outMidi - prevOut) > maxJump)
                maxJump = fabs(outMidi - prevOut);
            if (fabs(outMidi - refOut) > maxErr)
                maxErr = fabs(outMidi - refOut);
            prevOut = outMidi;
        }
        pl_poly_engine_destroy(&e);
        snprintf(d, sizeof(d),
                 "5.5 Hz +-55 ct (C4+5 ct): maxJump=%.3f st, maxErr=%.3f st",
                 maxJump, maxErr);
        check(maxJump < 0.25 && maxErr < 0.05, "UNIF2a", d);
    }

    /* (b) Step C4 -> D4: 28 ms Debounce, dev waehrenddessen auf +-1 st
     *     geklemmt (block 1: E4+1st, nicht E4+2st; ab block ~11: E4). */
    {
        double out1 = 0.0, out10 = 0.0, out12 = 0.0;
        int blk;
        ph = 0.0;
        e = unif_make_engine(0, PL_POLY_REF_SNAP_TO_NOTE, 0.0f, 0.0f);
        pl_poly_engine_note_on(e, 64, 100);
        for (blk = 0; blk < 8; ++blk)
            factor = unif_step(e, 60.0, 1, &ph);
        for (blk = 1; blk <= 14; ++blk) {
            double outMidi;
            factor = unif_step(e, 62.0, 1, &ph);
            outMidi = unif_out_midi(factor, 62.0);
            if (blk == 1)  out1 = outMidi;
            if (blk == 10) out10 = outMidi;
            if (blk == 12) out12 = outMidi;
        }
        pl_poly_engine_destroy(&e);
        snprintf(d, sizeof(d),
                 "Step C4->D4: blk1=%.3f blk10=%.3f blk12=%.3f st (Soll 65/65/64)",
                 out1, out10, out12);
        check(fabs(out1 - 65.0) < 0.05 && fabs(out10 - 65.0) < 0.05
              && fabs(out12 - 64.0) < 0.05, "UNIF2b", d);
    }
}

/* UNIF3: Unified Pitch Pull (1.0 s) at Pitch Snap = 0 %. */
static void test_unif3_pitch_pull(void)
{
    PL_PolyEngine* e = unif_make_engine(0, PL_POLY_REF_SNAP_TO_NOTE, 0.0f, 1.0f);
    double ph = 0.0;
    float factor;
    double firstOut, steadyOut;
    int blk, n3s;
    char d[260];

    pl_poly_engine_note_on(e, 64, 100);
    factor = unif_step(e, 60.3, 1, &ph);
    firstOut = unif_out_midi(factor, 60.3);
    n3s = 3 * ME_SR / ME_BLK;
    for (blk = 1; blk < n3s; ++blk)
        factor = unif_step(e, 60.3, 1, &ph);
    steadyOut = unif_out_midi(factor, 60.3);
    snprintf(d, sizeof(d),
             "Pull 1 s: first=%+.2f ct, after 3 s=%+.2f ct (Soll +30 / <3)",
             (firstOut - 64.0) * 100.0, (steadyOut - 64.0) * 100.0);
    check(fabs(firstOut - 64.3) < 0.02 && fabs(steadyOut - 64.0) < 0.03,
          "UNIF3a", d);

    /* 6 Hz +-20 ct Vibrato laeuft zu >75 % durch (>30 ct des 40-ct-pp). */
    {
        double minOut = 1.0e9, maxOut = -1.0e9;
        const int settle = ME_SR / 2 / ME_BLK;
        const int nRun = ME_SR / ME_BLK;
        for (blk = 0; blk < settle + nRun; ++blk) {
            const double t = (double)(blk * ME_BLK) / (double)ME_SR;
            const double inMidi = 60.3 + 0.2 * sin(2.0 * ME_PI * 6.0 * t);
            double out;
            factor = unif_step(e, inMidi, 1, &ph);
            out = unif_out_midi(factor, inMidi);
            if (blk >= settle) {
                if (out < minOut) minOut = out;
                if (out > maxOut) maxOut = out;
            }
        }
        snprintf(d, sizeof(d),
                 "Pull + 6 Hz +-20 ct: pp=%.1f ct (Soll >30 ct)",
                 (maxOut - minOut) * 100.0);
        check((maxOut - minOut) * 100.0 > 30.0, "UNIF3b", d);
    }

    /* >40 ms Pause + frischer Onset: Drift zurueckgesetzt (volle Expression). */
    {
        const int nPause = (int)(0.100 * ME_SR / ME_BLK); /* 100 ms */
        double onsetOut;
        int k;
        for (k = 0; k < nPause; ++k)
            factor = unif_step(e, 0.0, 0, &ph);
        factor = unif_step(e, 60.3, 1, &ph);
        onsetOut = unif_out_midi(factor, 60.3);
        snprintf(d, sizeof(d),
                 "Fresh onset after 100 ms pause: %+.2f ct (Soll +30)",
                 (onsetOut - 64.0) * 100.0);
        check(fabs(onsetOut - 64.3) < 0.03, "UNIF3c", d);
    }
    pl_poly_engine_destroy(&e);
}

/* UNIF4: Setter-Clamps, NaN/Inf-Sicherheit und RT-Guard. */
static void test_unif4_rt_and_safety(void)
{
    PL_PolyEngine* e;
    float in[ME_BLK], out[ME_BLK];
    const float* pin[1] = { in };
    float* pout[1] = { out };
    int blk, fin = 1;
    char d[260];

    e = pl_poly_engine_create();
    pl_poly_engine_set_fft_size(e, 1024, 8);
    pl_poly_engine_set_max_voices(e, 4);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_set_glide_ms(e, 0.0f);
    pl_poly_engine_prepare(e, (double)ME_SR, 1, ME_BLK);

    /* Setter-Clamps: non-finite -> Default (snap 100 / pull 0). */
    {
        float snapNaN, snapInf, snapLo, snapHi, snapOk;
        float pullNaN, pullInf, pullLo, pullHi, pullOk;
        pl_poly_engine_set_pitch_snap(e, NAN);
        snapNaN = pl_poly_engine_get_pitch_snap(e);
        pl_poly_engine_set_pitch_snap(e, INFINITY);
        snapInf = pl_poly_engine_get_pitch_snap(e);
        pl_poly_engine_set_pitch_snap(e, -50.0f);
        snapLo = pl_poly_engine_get_pitch_snap(e);
        pl_poly_engine_set_pitch_snap(e, 150.0f);
        snapHi = pl_poly_engine_get_pitch_snap(e);
        pl_poly_engine_set_pitch_snap(e, 50.0f);
        snapOk = pl_poly_engine_get_pitch_snap(e);
        pl_poly_engine_set_pitch_pull(e, NAN);
        pullNaN = pl_poly_engine_get_pitch_pull(e);
        pl_poly_engine_set_pitch_pull(e, INFINITY);
        pullInf = pl_poly_engine_get_pitch_pull(e);
        pl_poly_engine_set_pitch_pull(e, -1.0f);
        pullLo = pl_poly_engine_get_pitch_pull(e);
        pl_poly_engine_set_pitch_pull(e, 9.0f);
        pullHi = pl_poly_engine_get_pitch_pull(e);
        pl_poly_engine_set_pitch_pull(e, 1.5f);
        pullOk = pl_poly_engine_get_pitch_pull(e);
        snprintf(d, sizeof(d),
                 "clamps: snap N/I/lo/hi/ok=%.0f/%.0f/%.0f/%.0f/%.0f "
                 "pull N/I/lo/hi/ok=%.1f/%.1f/%.1f/%.1f/%.1f",
                 snapNaN, snapInf, snapLo, snapHi, snapOk,
                 pullNaN, pullInf, pullLo, pullHi, pullOk);
        check(fabs(snapNaN - 100.0f) < 1e-3 && fabs(snapInf - 100.0f) < 1e-3
              && fabs(snapLo) < 1e-3 && fabs(snapHi - 100.0f) < 1e-3
              && fabs(snapOk - 50.0f) < 1e-3
              && fabs(pullNaN) < 1e-3 && fabs(pullInf) < 1e-3
              && fabs(pullLo) < 1e-3 && fabs(pullHi - 4.0f) < 1e-3
              && fabs(pullOk - 1.5f) < 1e-3, "UNIF4a", d);
    }

    /* Audio-/Detektor-NaN/Inf + Modus-Sweep unter RT-Guard. */
    pl_poly_engine_note_on(e, 64, 100);
    pl_rt_guard_reset();
    for (blk = 0; blk < 64; ++blk) {
        int k;
        for (k = 0; k < ME_BLK; ++k) {
            int idx = blk * ME_BLK + k;
            in[k] = 0.25f * (float)sin(2.0 * ME_PI * 266.18
                                      * (double)idx / (double)ME_SR);
            if (idx % 37 == 0) in[k] = NAN;
            else if (idx % 41 == 0) in[k] = INFINITY;
        }
        pl_poly_engine_set_reference(e, ((blk / 8) % 2)
            ? PL_POLY_REF_FIXED_A4 : PL_POLY_REF_SNAP_TO_NOTE);
        pl_poly_engine_set_pitch_snap(e, (float)((blk * 7) % 101));
        pl_poly_engine_set_pitch_pull(e, (float)((blk % 9) * 0.5f));
        if (blk == 5) pl_poly_engine_set_detected_f0(e, NAN, 1);
        else if (blk == 6) pl_poly_engine_set_detected_f0(e, INFINITY, 1);
        else pl_poly_engine_set_detected_f0(e, 266.18f, 1);
        pl_rt_guard_enter("UNIF4 engine");
        pl_poly_engine_process(e, pin, pout, 1, ME_BLK);
        pl_rt_guard_exit();
        if (!all_finite(out, ME_BLK))
            fin = 0;
    }
    {
        int viol = pl_rt_guard_violation_count();
        snprintf(d, sizeof(d),
                 "Engine sweep: finite=%d rt_viol=%d", fin, viol);
        check(fin && viol == 0, "UNIF4b", d);
    }
    pl_poly_engine_destroy(&e);

    /* Instance-Sweep: MIDI Mono/Poly, Target/Fixed, snap/pull, NaN/Inf. */
    {
        PL_Instance* inst = pl_instance_create();
        PL_ParamBlock b;
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        float inL[ME_BLK], inR[ME_BLK], outL[ME_BLK], outR[ME_BLK];
        const float* ipin[2] = { inL, inR };
        float* ipout[2] = { outL, outR };
        int no = 0, k, fin2 = 1;
        init_defaults(&b);
        b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
        b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_SNAP_TO_NOTE;
        b.value[PL_PARAM_FFT_SIZE] = 0.0f;
        b.value[PL_PARAM_GLIDE_MS] = 0.0f;
        b.value[PL_PARAM_DRY_WET] = 100.0f;
        pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 2, 2, &b);
        pl_rt_guard_reset();
        for (blk = 0; blk < 96; ++blk) {
            PL_MidiInEvent evs[1] = {0};

            int nev = 0;
            if (blk % 8 == 0) {
                b.value[PL_PARAM_PITCH_SOURCE] =
                    ((blk / 8) % 2) ? (float)PL_SRC_MIDI_MONO
                                    : (float)PL_SRC_MIDI_POLY;
                b.value[PL_PARAM_PITCH_REFERENCE] =
                    ((blk / 16) % 2) ? (float)PL_REF_FIXED_A4
                                     : (float)PL_REF_SNAP_TO_NOTE;
                b.generation++;
            }
            if (blk % 12 == 0) {
                b.value[PL_PARAM_HARMONY_TRACK] = (float)((blk * 11) % 101);
                b.value[PL_PARAM_HARMONY_PULL_SEC] =
                    (float)((blk % 9) * 0.5f);
                b.generation++;
            }
            if (blk == 24) { b.value[PL_PARAM_HARMONY_TRACK] = NAN;
                             b.generation++; }
            if (blk == 25) { b.value[PL_PARAM_HARMONY_TRACK] = INFINITY;
                             b.generation++; }
            if (blk == 26) { b.value[PL_PARAM_HARMONY_PULL_SEC] = NAN;
                             b.generation++; }
            if (blk == 27) { b.value[PL_PARAM_HARMONY_PULL_SEC] = INFINITY;
                             b.generation++; }
            for (k = 0; k < ME_BLK; ++k) {
                int idx = blk * ME_BLK + k;
                inL[k] = 0.25f * (float)sin(2.0 * ME_PI * 266.18
                                            * (double)idx / (double)ME_SR);
                if (idx % 37 == 0) inL[k] = NAN;
                else if (idx % 41 == 0) inL[k] = INFINITY;
                inR[k] = inL[k];
            }
            if (blk == 0)
                evs[nev++] = mk_ev(PL_MIDIIN_NOTE_ON, 64, 100, 0, 0);
            pl_rt_guard_enter("UNIF4 instance");
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, ipin, ipout, 2, 2, ME_BLK,
                                nev ? evs : NULL, nev,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
            pl_rt_guard_exit();
            if (!all_finite(outL, ME_BLK) || !all_finite(outR, ME_BLK))
                fin2 = 0;
        }
        {
            int viol2 = pl_rt_guard_violation_count();
            snprintf(d, sizeof(d),
                     "Instance sweep: finite=%d rt_viol=%d", fin2, viol2);
            check(fin2 && viol2 == 0, "UNIF4c", d);
        }
        pl_instance_destroy(&inst);
    }
}

/* UNIF5: WP-118b UI-Telemetrie-Seqlock. Detektor-f0 und uiVoiceFactor[]
 * werden im selben Schnappschuss veroeffentlicht; die UI sieht nie neues f0
 * mit dem Stimmen-Faktor des Vorgaengerblocks. */
static void test_unif5_ui_telemetry_pitch_factor_sync(void)
{
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiInEvent ev[3] = {0};

    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    PL_UiState ui;
    float inL[ME_BLK], inR[ME_BLK], outL[ME_BLK], outR[ME_BLK];
    const float* pin[2] = { inL, inR };
    float* pout[2] = { outL, outR };
    double phase = 0.0;
    const int nBlocks = (int)(0.6 * ME_SR / ME_BLK + 0.5);
    int blk, v, no = 0;
    unsigned long long voicedBlocks = 0, checks = 0, fails = 0;
    double maxAbsCt = 0.0;
    int finiteOk = 1;
    char d[300];

    init_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]     = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_PITCH_REFERENCE]  = (float)PL_REF_SNAP_TO_NOTE;
    b.value[PL_PARAM_HARMONY_TRACK]    = 100.0f; /* Pitch Snap = 100 % */
    b.value[PL_PARAM_HARMONY_PULL_SEC] = 0.0f;
    b.value[PL_PARAM_GLIDE_MS]         = 34.0f;
    b.value[PL_PARAM_PORTAMENTO_MODE]  = 8.0f;
    b.value[PL_PARAM_ENGINE_MOTOR]     = (float)PL_VOICE_MOTOR_PSOLA;
    b.value[PL_PARAM_FFT_SIZE]         = 0.0f;   /* 1024 */
    b.value[PL_PARAM_DRY_WET]          = 100.0f;

    pl_instance_prepare(inst, (double)ME_SR, ME_BLK, 2, 2, &b);

    ev[0] = mk_ev(PL_MIDIIN_NOTE_ON, 60, 100, 0, 0);
    ev[1] = mk_ev(PL_MIDIIN_NOTE_ON, 64, 100, 0, 0);
    ev[2] = mk_ev(PL_MIDIIN_NOTE_ON, 67, 100, 0, 0);

    pl_rt_guard_reset();
    for (blk = 0; blk < nBlocks; ++blk) {
        int k;
        for (k = 0; k < ME_BLK; ++k) {
            const double t = (double)(blk * ME_BLK + k) / (double)ME_SR;
            const double midi = 60.0
                + 1.5 * sin(2.0 * ME_PI * 5.0 * t);
            const double f = 440.0 * exp2((midi - 69.0) / 12.0);
            phase += 2.0 * ME_PI * f / (double)ME_SR;
            if (phase >= 2.0 * ME_PI)
                phase -= 2.0 * ME_PI;
            inL[k] = 0.25f * (float)sin(phase);
            inR[k] = inL[k];
        }
        pl_rt_guard_enter("UNIF5 instance");
        pl_instance_begin_block(inst, &b);
        pl_instance_process(inst, pin, pout, 2, 2, ME_BLK,
                            (blk == 0) ? ev : NULL, (blk == 0) ? 3 : 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();
        if (!all_finite(outL, ME_BLK) || !all_finite(outR, ME_BLK))
            finiteOk = 0;

        pl_instance_get_ui(inst, &ui);
        if (ui.voiced && ui.f0 > 0.0f) {
            voicedBlocks++;
            for (v = 0; v < PL_MAX_VOICES; ++v) {
                if (ui.voiceState[v] != PL_VOICE_ACTIVE
                    || !(ui.voiceFactor[v] > 0.0f))
                    continue;
                if (ui.voiceNote[v] < 0) {
                    fails++;
                    continue;
                }
                {
                    const double targetHz = 440.0
                        * exp2(((double)ui.voiceNote[v] - 69.0) / 12.0);
                    const double cents = 1200.0
                        * log2(((double)ui.f0 * (double)ui.voiceFactor[v])
                               / targetHz);
                    const double ac = fabs(cents);
                    if (ac > maxAbsCt)
                        maxAbsCt = ac;
                    checks++;
                    if (ac > 15.0)
                        fails++;
                }
            }
        }
    }
    {
        const int viol = pl_rt_guard_violation_count();
        snprintf(d, sizeof(d),
                 "UI sync: voicedBlocks=%llu checks=%llu fails=%llu "
                 "max=%.2f ct (Soll <=15), finite=%d",
                 voicedBlocks, checks, fails, maxAbsCt, finiteOk);
        check(voicedBlocks > 0 && checks > 0 && fails == 0 && finiteOk,
              "UNIF5a", d);
        snprintf(d, sizeof(d),
                 "UNIF5 RT-Guard: viol=%d (Soll 0), blocks=%d",
                 viol, nBlocks);
        check(viol == 0, "UNIF5b", d);
    }
    pl_instance_destroy(&inst);
}

int main(void)
{
    printf("PitchLab Paket M - MIDI-Expressivitaet & 16 Stimmen (SR=%d)\n", ME_SR);
    test_m1_16_voices();
    test_m2_velocity_depth();
    test_m3_mod_wheel_vibrato();
    test_m4_aftertouch();
    test_m5_pitch_wheel_all_modes();
    test_m6_rt_guard_stress();
    test_m_cc1_persistence();
    test_unif1_pitch_snap();
    test_unif2_hysteresis();
    test_unif3_pitch_pull();
    test_unif4_rt_and_safety();
    test_unif5_ui_telemetry_pitch_factor_sync();
    printf("\nSUMMARY: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
