/*
 * PitchLab - QA-Lifecycle-Test (Meilenstein P7)
 *
 * Reines C, ohne JUCE/SAF. Zweck: reproduzierbare Last fuer die
 * Sanitizer-Laeufe (ASan/UBSan/TSan) und den Speicherleck-Check.
 *
 * Abgedeckt:
 *   L1 Codec: pitch_shifter_create/init/initCodec/process/destroy,
 *             mehrfaches (Re-)Init im Betrieb (FFT-/Oszillationswechsel).
 *   L2 Voice-Pool + Poly-Engine: create/prepare/reset/destroy mehrfach,
 *             maxVoices-Wechsel 1..8, Mix-Moduswechsel, Dry/Wet, Spread,
 *             Note-On/Off/Steal im laufenden Prozess.
 *   L3 MIDI-Delay-Ring: create/reset/set_delay/push/pop/destroy inkl.
 *             Latenzaenderung waehrend ausstehender Events.
 *   L4 Detektor + MIDI-Out: create/reset/process/destroy.
 *
 * Das ist ein Funktions-/Lebenszyklus-Test (kein DSP-Genauigkeitstest):
 * PASS = keine Crashes und alle APIs liefern sinnvolle Rueckgaben. Die
 * eigentliche Haerte entsteht unter -fsanitize=address/undefined/thread.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_compat.h"
#include "pitch_shifter_codec.h"
#include "pl_poly_engine.h"
#include "pl_voice_pool.h"
#include "pl_midi_delay.h"
#include "pl_midi_out.h"
#include "pl_pitch_detect.h"

#define SR  ( 48000 )
#define BLK ( 128 )

static int g_fail = 0;
static void check(int cond, const char* name)
{
    printf("[%s] %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond)
        g_fail++;
}

static float sine440(long t)
{
    return 0.4f * (float)sin(2.0 * SAF_PId * 440.0 * (double)t / (double)SR);
}

/* ------------------------------------------------------------------ */
/* L1: Codec-Lebenszyklus mit mehrfachem Re-Init                      */
/* ------------------------------------------------------------------ */
static void test_codec_cycles(void)
{
    int ok = 1;
    int cycle;

    for (cycle = 0; cycle < 3; ++cycle) {
        void* hPS = NULL;
        int fftOpt;
        float inb[2][BLK];
        float outb[2][BLK];
        const float* pin[2];
        float* pout[2];
        int i, ch;

        pitch_shifter_create(&hPS);
        if (!hPS) { ok = 0; continue; }
        pitch_shifter_init(hPS, SR);
        pitch_shifter_setNumChannels(hPS, 2);
        pitch_shifter_setPitchShiftFactor(hPS, 1.0f);
        pitch_shifter_setSmoothingTimeMs(hPS, 80.0f);
        (void)pitch_shifter_initCodec(hPS);

        /* Re-Init im Betrieb: FFT-Groesse wechseln (loest Neuaufbau aus). */
        for (fftOpt = 0; fftOpt < 4; ++fftOpt) {
            pitch_shifter_setFFTSizeOption(hPS, (PITCH_SHIFTER_FFTSIZE_OPTIONS)fftOpt);
            pitch_shifter_setOSampOption(hPS, (PITCH_SHIFTER_OSAMP_OPTIONS)0);
            (void)pitch_shifter_initCodec(hPS);

            for (i = 0; i < BLK; ++i) {
                inb[0][i] = sine440((long)i);
                inb[1][i] = inb[0][i];
            }
            for (ch = 0; ch < 2; ++ch) { pin[ch] = inb[ch]; pout[ch] = outb[ch]; }
            pitch_shifter_process(hPS, pin, pout, 2, 2, BLK);
        }

        pitch_shifter_destroy(&hPS);
        if (hPS != NULL) ok = 0;
    }
    check(ok, "L1 Codec create/init/reinit/process/destroy x3");
}

/* ------------------------------------------------------------------ */
/* L2: Poly-Engine / Voice-Pool                                       */
/* ------------------------------------------------------------------ */
static void test_poly_cycles(void)
{
    int ok = 1;
    int cycle;

    for (cycle = 0; cycle < 2; ++cycle) {
        PL_PolyEngine* e = pl_poly_engine_create();
        float inb[2][BLK];
        float outb[2][BLK];
        const float* pin[2];
        float* pout[2];
        int i, ch, v, mode, round;

        if (!e) { ok = 0; continue; }
        pl_poly_engine_prepare(e, (double)SR, 2, BLK);
        pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
        pl_poly_engine_set_a4(e, 440.0f);

        /* Mehrfaches Prepare/Reset (entspricht prepareToPlay/releaseResources). */
        for (round = 0; round < 3; ++round) {
            pl_poly_engine_prepare(e, (double)SR, 2, BLK);
            pl_poly_engine_reset(e);
        }

        /* maxVoices + Mix-Modus im Betrieb wechseln. */
        for (v = 1; v <= PL_MAX_VOICES; ++v) {
            pl_poly_engine_set_max_voices(e, v);
            for (mode = 0; mode <= 2; ++mode) {
                pl_poly_engine_set_mix_mode(e, mode);
                pl_poly_engine_set_dry_wet(e, 1.0f);
                pl_poly_engine_set_spread(e, 0.35f);

                /* Ein paar Noten, inkl. Steal bei kleiner Stimmenzahl. */
                pl_poly_engine_note_on(e, 60, 100);
                pl_poly_engine_note_on(e, 64, 100);
                pl_poly_engine_note_on(e, 67, 100);
                pl_poly_engine_note_on(e, 72, 100);

                for (i = 0; i < BLK; ++i) {
                    inb[0][i] = sine440((long)i);
                    inb[1][i] = 0.5f * inb[0][i];
                }
                for (ch = 0; ch < 2; ++ch) { pin[ch] = inb[ch]; pout[ch] = outb[ch]; }
                pl_poly_engine_process(e, pin, pout, 2, BLK);
                pl_poly_engine_process(e, pin, pout, 2, BLK);

                pl_poly_engine_note_off(e, 64);
                pl_poly_engine_all_notes_off(e);
                pl_poly_engine_process(e, pin, pout, 2, BLK);
            }
        }

        /* Latenz = tatsaechliche Gruppenlaufzeit (FRAME+FFT, Default 4224). */
        if (pl_poly_engine_get_latency(e) != 4224) ok = 0;

        pl_poly_engine_destroy(&e);
        if (e != NULL) ok = 0;
    }
    check(ok, "L2 Poly-Engine prepare/reset/maxVoices/mix/process/destroy");
}

/* ------------------------------------------------------------------ */
/* L3: MIDI-Delay-Ring inkl. Latenzaenderung                          */
/* ------------------------------------------------------------------ */
static void test_midi_delay(void)
{
    PL_MidiDelay* md = pl_midi_delay_create(64);
    PL_MidiEvent ev;
    PL_MidiEvent out[16];
    int offs[16];
    int ok = 1;
    int i, n;

    if (!md) { check(0, "L3 MIDI-Delay create"); return; }

    pl_midi_delay_set_delay(md, 3200);
    memset(&ev, 0, sizeof ev);
    ev.type = PL_MIDI_NOTE_ON; ev.channel = 1; ev.note = 69; ev.velocity = 100;

    for (i = 0; i < 8; ++i)
        (void)pl_midi_delay_push(md, (long long)(i * BLK), &ev);

    /* Latenz mitten im Flug aendern (Remap im naechsten pop). */
    pl_midi_delay_set_delay(md, 1600);
    n = pl_midi_delay_pop(md, 0, 4096, out, offs, 16);
    if (n < 0 || n > 16) ok = 0;

    pl_midi_delay_reset(md);
    pl_midi_delay_set_delay(md, 0);
    n = pl_midi_delay_pop(md, 0, BLK, out, offs, 16);
    if (n != 0) ok = 0;

    pl_midi_delay_destroy(&md);
    if (md != NULL) ok = 0;
    check(ok, "L3 MIDI-Delay push/pop/remap/reset/destroy");
}

/* ------------------------------------------------------------------ */
/* L4: Detektor + MIDI-Out (Eingangs-Steuerpfad)                      */
/* ------------------------------------------------------------------ */
static void test_detect_midi(void)
{
    PL_PitchDetector* det = pl_pitch_detect_create();
    PL_MidiOut* mo = pl_midi_out_create();
    float buf[BLK];
    PL_PitchResult res;
    PL_MidiEvent evs[8];
    int ok = 1;
    int i, blk;

    if (!det || !mo) { ok = 0; }
    else {
        pl_pitch_detect_prepare(det, (double)SR);
        pl_pitch_detect_reset(det);
        pl_midi_out_reset(mo);
        pl_midi_out_setA4(mo, 440.0f);
        pl_midi_out_setBendRange(mo, 2);
        pl_midi_out_setChannel(mo, 1);
        for (blk = 0; blk < 40; ++blk) {
            int framePos = -1;
            int got;
            for (i = 0; i < BLK; ++i)
                buf[i] = sine440((long)(blk * BLK + i));
            got = pl_pitch_detect_process(det, buf, BLK, &res, &framePos);
            if (got)
                (void)pl_midi_out_process(mo, &res, (float)BLK / (float)SR, evs, 8);
        }
    }
    if (det) pl_pitch_detect_destroy(&det);
    if (mo)  pl_midi_out_destroy(&mo);
    if (det != NULL || mo != NULL) ok = 0;
    check(ok, "L4 Detektor/MIDI-Out create/process/destroy");
}

int main(void)
{
    printf("PitchLab P7 Lifecycle/Leak-Test (SR=%d, block=%d)\n", SR, BLK);
    test_codec_cycles();
    test_poly_cycles();
    test_midi_delay();
    test_detect_midi();
    printf("SUMMARY: %d failure(s)\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
