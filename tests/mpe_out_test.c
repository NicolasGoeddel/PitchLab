/*
 * PitchLab - WP-87a Multi-Voice MIDI-Out & MPE-Out tests (MO1..MO10).
 *
 * Pure C11, deterministic, synthetic, RT-Guard verified:
 *   MO1 Legacy bit-identity (Pitch Detect default = explicit 0)
 *   MO2 MPE Lower Zone handshake, bend-range RPN, deactivate teardown
 *   MO3 Multi-voice MPE pitch/CC74 accuracy, ordering, unified legato
 *   MO4 16-voice MPE clipping (15 channels) and recovery
 *   MO5 Standard poly MIDI on Ch 1, duplicate unison refcounting
 *   MO6 Audio-gate hangover, panic on Ch 1..16, RT-Guard
 *   MO7 PL_Instance Scale SATB / 16-voice Custom Choir / Fixed Stack / Freeze
 *   MO8 Unified MPE legato sweeps, onset retrigger/refractory, bend rail,
 *       continuous Channel Pressure, cold-start silence
 *   MO9 Latency alignment (PSOLA 0-delay, Vocoder L-D, Fixed Root full L)
 *       and fast-attack Velocity/Channel Pressure envelope
 *   MO10 Native poly-expression 16-voice mode (Ch 1..16, no MCM/RPN)
 */

#include "pl_instance.h"
#include "pl_freeze.h"
#include "pl_midi_delay.h"
#include "pl_midi_out.h"
#include "pl_midi_types.h"
#include "pl_mpe_out.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"
#include "pl_rt_guard.h"
#include "pl_voice_pool.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MO_SR (48000)
#define MO_BLK (256)
#define MO_PI (3.14159265358979323846)
#define MO_DT ((float)MO_BLK / (float)MO_SR)

static int g_failures = 0;

static void check(int cond, const char* id, const char* msg)
{
    printf("  [%s] %-30s %s\n", cond ? "PASS" : "FAIL", id, msg ? msg : "");
    if (!cond) ++g_failures;
}

/* --- Common helpers ------------------------------------------------------- */

static void init_param_block(PL_ParamBlock* pb)
{
    int i;
    memset(pb, 0, sizeof(*pb));
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        const PL_ParamId id = pl_params_id_at(i);
        if (d != NULL && (int)id >= 0 && (int)id < PL_PARAM_COUNT)
            pb->value[(int)id] = (float)d->def;
    }
    pb->generation = 0;
}

static void fill_sine(float* buf, int n, double hz, float amp, double* phase)
{
    const double inc = 2.0 * MO_PI * hz / (double)MO_SR;
    int i;
    for (i = 0; i < n; ++i)
        buf[i] = amp * (float)sin(*phase + inc * (double)i);
    *phase = fmod(*phase + inc * (double)n, 2.0 * MO_PI);
}

static int run_instance_block(PL_Instance* inst, PL_ParamBlock* pb, float* inBuf, float* outBuf,
                              int blk, PL_MidiOutEvent* evs, int maxEv)
{
    const float* inPtr[1] = {inBuf};
    float* outPtr[1] = {outBuf};
    int nEv = 0;

    pb->generation++;
    pl_instance_begin_block(inst, pb);
    pl_instance_process(inst, (const float* const*)inPtr, outPtr, 1, 1, blk, NULL, 0, evs, maxEv,
                        &nEv);
    return nEv;
}

static int ev_cc_is(const PL_MidiEvent* e, int ch, int cc, int val)
{
    return e->type == PL_MIDI_CC && e->channel == ch && e->note == cc && e->velocity == val;
}

static void frame_default(PL_MpeFrame* f, int mode, int audioGated)
{
    int i;
    memset(f, 0, sizeof(*f));
    f->enabled = 1;
    f->mode = mode;
    f->audioGated = audioGated;
    f->voiced = 1;
    f->rms = 0.25f; /* -12 dBFS: above the default -48 dBFS floor */
    f->nVoices = 0;
    for (i = 0; i < PL_MPE_MAX_VOICES; ++i) {
        f->voice[i].active = 0;
        f->voice[i].targetNote = -1;
        f->voice[i].continuousMidi = -1.0f;
        f->voice[i].formantPct = 0.0f;
        f->voice[i].gainScale = 1.0f;
    }
}

static void voice_set(PL_MpeFrame* f, int v, int active, int targetNote, float continuousMidi,
                      float formantPct)
{
    f->voice[v].active = active;
    f->voice[v].targetNote = targetNote;
    f->voice[v].continuousMidi = continuousMidi;
    f->voice[v].formantPct = formantPct;
    f->voice[v].gainScale = 1.0f;
}

static int count_type(const PL_MidiEvent* evs, int n, int type)
{
    int i, c = 0;
    for (i = 0; i < n; ++i)
        if (evs[i].type == type) ++c;
    return c;
}

static int find_event_idx(const PL_MidiEvent* evs, int n, int type, int ch, int note)
{
    int i;
    for (i = 0; i < n; ++i) {
        if (evs[i].type != type) continue;
        if (ch >= 0 && evs[i].channel != ch) continue;
        if (note >= 0 && evs[i].note != note) continue;
        return i;
    }
    return -1;
}

static int count_channel_pressure(const PL_MidiEvent* evs, int n, int ch)
{
    int i, c = 0;
    for (i = 0; i < n; ++i)
        if (evs[i].type == PL_MIDI_CHANNEL_PRESSURE && (ch < 0 || evs[i].channel == ch)) ++c;
    return c;
}

static int last_bend_on_ch(const PL_MidiEvent* evs, int n, int ch, int* outBend)
{
    int i, found = 0;
    for (i = 0; i < n; ++i) {
        if (evs[i].type == PL_MIDI_PITCH_BEND && evs[i].channel == ch) {
            *outBend = evs[i].bend14;
            found = 1;
        }
    }
    return found;
}

static int last_pressure_on_ch(const PL_MidiEvent* evs, int n, int ch)
{
    int i, v = -1;
    for (i = 0; i < n; ++i)
        if (evs[i].type == PL_MIDI_CHANNEL_PRESSURE && evs[i].channel == ch) v = evs[i].velocity;
    return v;
}

/* Open-note tracker per (channel, note). */
typedef struct {
    int open[17][128];
    int negative;
    int totalOn;
    int totalOff;
} OpenTracker;

static void ot_reset(OpenTracker* t)
{
    memset(t, 0, sizeof(*t));
}

static void ot_apply(OpenTracker* t, const PL_MidiEvent* e)
{
    const int type = pl_midi_event_effective_type(e);
    const int ch = e->channel;
    if (ch < 1 || ch > 16 || e->note < 0 || e->note >= 128) return;
    if (type == PL_MIDI_NOTE_ON) {
        if (t->open[ch][e->note] == 0) {
            t->open[ch][e->note] = 1;
            ++t->totalOn;
        }
    } else if (type == PL_MIDI_NOTE_OFF) {
        if (t->open[ch][e->note] > 0) {
            t->open[ch][e->note] = 0;
            ++t->totalOff;
        } else {
            t->negative = 1;
        }
    }
}

static int ot_open_count(const OpenTracker* t)
{
    int ch, n, c = 0;
    for (ch = 1; ch <= 16; ++ch)
        for (n = 0; n < 128; ++n)
            c += t->open[ch][n];
    return c;
}

/* --- MO1: Legacy bit-identity ---------------------------------------------- */

typedef struct {
    int type, channel, note, velocity, bend14;
} EvRec;

static int collect_legacy_events(EvRec* recs, int maxRecs, int* nRec, const PL_MidiOutEvent* evs,
                                 int nEv)
{
    int i;
    for (i = 0; i < nEv; ++i) {
        if (*nRec >= maxRecs) return 0;
        recs[*nRec].type = evs[i].event.type;
        recs[*nRec].channel = evs[i].event.channel;
        recs[*nRec].note = evs[i].event.note;
        recs[*nRec].velocity = evs[i].event.velocity;
        recs[*nRec].bend14 = evs[i].event.bend14;
        ++(*nRec);
    }
    return 1;
}

static void test_mo1(void)
{
    static EvRec recA[4096];
    static EvRec recB[4096];
    int nA = 0, nB = 0;
    int okA = 1, okB = 1;
    int noteOns = 0, noteOffs = 0, bends = 0;
    int ccEvents = 0, wrongChannel = 0;
    int clipped = 0, activeMax = 0;
    int run;
    const int toneSamples = (int)(0.8 * (double)MO_SR);
    const int totalSamples = (int)(1.4 * (double)MO_SR);

    printf("\n[MO1] Legacy Bit-Identity (Pitch Detect)\n");

    for (run = 0; run < 2; ++run) {
        PL_ParamBlock pb;
        PL_Instance* inst;
        float inBuf[MO_BLK];
        float outBuf[MO_BLK];
        PL_MidiOutEvent evs[PL_INSTANCE_MAX_OUT_EVENTS];
        double phase = 0.0;
        int pos = 0;
        PL_UiState ui;

        init_param_block(&pb);
        pb.value[PL_PARAM_ENGINE_MOTOR] = 3.0f; /* WSOLA */
        pb.value[PL_PARAM_PITCH_SOURCE] = 0.0f; /* Free */
        pb.value[PL_PARAM_DRY_WET] = 100.0f;
        pb.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
        if (run == 1) {
            pb.value[PL_PARAM_MIDI_OUT_MODE] = 0.0f; /* explicit default */
        }
        inst = pl_instance_create();
        if (inst == NULL) {
            check(0, "MO1 create", "pl_instance_create failed");
            return;
        }
        pl_instance_prepare(inst, (double)MO_SR, MO_BLK, 1, 1, &pb);
        if (run == 1) pl_instance_set_param(inst, PL_PARAM_MIDI_OUT_MODE, 0.0);
        pl_instance_service(inst);
        pl_instance_service(inst);

        while (pos + MO_BLK <= totalSamples) {
            int nEv, i;
            if (pos < toneSamples)
                fill_sine(inBuf, MO_BLK, 440.0, 0.30f, &phase);
            else
                memset(inBuf, 0, sizeof(inBuf));
            nEv = run_instance_block(inst, &pb, inBuf, outBuf, MO_BLK, evs,
                                     PL_INSTANCE_MAX_OUT_EVENTS);
            for (i = 0; i < nEv; ++i) {
                const PL_MidiEvent* e = &evs[i].event;
                if (run == 0) {
                    if (!collect_legacy_events(recA, 4096, &nA, &evs[i], 1)) okA = 0;
                    if (e->type == PL_MIDI_NOTE_ON && e->velocity > 0)
                        ++noteOns;
                    else if (e->type == PL_MIDI_NOTE_OFF ||
                             (e->type == PL_MIDI_NOTE_ON && e->velocity == 0))
                        ++noteOffs;
                    else if (e->type == PL_MIDI_PITCH_BEND)
                        ++bends;
                    if (e->type == PL_MIDI_CC || e->type == PL_MIDI_CHANNEL_PRESSURE) ++ccEvents;
                    if (e->channel != 1) ++wrongChannel;
                } else {
                    if (!collect_legacy_events(recB, 4096, &nB, &evs[i], 1)) okB = 0;
                }
            }
            if (run == 0 && ((pos / MO_BLK) % 16) == 0) {
                pl_instance_get_ui(inst, &ui);
                if (ui.midiOutClippedVoices != 0) clipped = 1;
                if (ui.midiOutActiveVoices > activeMax) activeMax = ui.midiOutActiveVoices;
            }
            pos += MO_BLK;
        }
        pl_instance_get_ui(inst, &ui);
        if (ui.midiOutClippedVoices != 0) clipped = 1;
        if (ui.midiOutActiveVoices > activeMax) activeMax = ui.midiOutActiveVoices;
        pl_instance_destroy(&inst);
    }

    {
        int identical = okA && okB && nA > 0 && nA == nB;
        int i;
        if (identical) {
            for (i = 0; i < nA; ++i) {
                if (recA[i].type != recB[i].type || recA[i].channel != recB[i].channel ||
                    recA[i].note != recB[i].note || recA[i].velocity != recB[i].velocity ||
                    recA[i].bend14 != recB[i].bend14) {
                    identical = 0;
                    break;
                }
            }
        }
        check(identical, "MO1a default 0 == explicit 0", "event streams bit-identical");
    }
    check(noteOns > 0 && noteOffs > 0 && bends > 0, "MO1b channel-1 Note-On/Bend/Note-Off present",
          "legacy event classes seen");
    check(ccEvents == 0 && wrongChannel == 0, "MO1c no CC/CC74/RPN and channel 1 only",
          "zero CC / channel pressure / non-Ch1");
    check(clipped == 0 && activeMax <= 1, "MO1d telemetry (clipped 0, active <= 1)",
          "legacy single note");
}

/* --- MO2: MPE Lower Zone handshake & teardown ----------------------------- */

static void test_mo2(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    int n;
    int i;
    int handshakeOk = 1;
    int rpn24Ok = 1;
    int deactivateOk = 1;
    int sawNoteOff = 0, sawBendCenter = 0, sawMcmDisable = 0;

    static const int expCh[11] = {1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2};
    static const int expCc[11] = {101, 100, 6, 101, 100, 101, 100, 6, 38, 101, 100};
    static const int expVal[11] = {0, 6, 15, 127, 127, 0, 0, 48, 0, 127, 127};

    printf("\n[MO2] MPE Lower Zone Handshake & Teardown\n");
    check(m != NULL, "MO2 create", NULL);
    if (m == NULL) return;

    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 0);
    f.nVoices = 0;
    pl_mpe_out_reset(m);

    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    if (n != 11) handshakeOk = 0;
    for (i = 0; i < n && i < 11; ++i) {
        if (!ev_cc_is(&ev[i], expCh[i], expCc[i], expVal[i])) handshakeOk = 0;
    }
    check(handshakeOk, "MO2a MCM + RPN0 handshake (11 events)",
          "Ch1 CC101/100/6=15 + Ch2 RPN0 CC6=48");

    pl_mpe_out_set_bend_range(m, 24);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    if (n != 6) rpn24Ok = 0;
    if (n >= 6) {
        if (!ev_cc_is(&ev[0], 2, 101, 0) || !ev_cc_is(&ev[1], 2, 100, 0) ||
            !ev_cc_is(&ev[2], 2, 6, 24) || !ev_cc_is(&ev[3], 2, 38, 0) ||
            !ev_cc_is(&ev[4], 2, 101, 127) || !ev_cc_is(&ev[5], 2, 100, 127))
            rpn24Ok = 0;
    }
    check(rpn24Ok, "MO2b bend range 24 re-emits RPN0 on Ch 2", "6 events, CC6=24");

    /* Start a note with a non-centered bend, then deactivate. */
    f.nVoices = 1;
    voice_set(&f, 0, 1, 60, 60.5f, 0.0f);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    {
        int noteOnIdx = find_event_idx(ev, n, PL_MIDI_NOTE_ON, 2, 60);
        check(noteOnIdx >= 0, "MO2c member note starts on Ch 2", "Note-On 60");
        n = pl_mpe_out_deactivate(m, ev, 128);
        for (i = 0; i < n; ++i) {
            if (ev[i].type == PL_MIDI_NOTE_OFF && ev[i].channel == 2 && ev[i].note == 60)
                sawNoteOff = 1;
            if (ev[i].type == PL_MIDI_PITCH_BEND && ev[i].channel == 2 && ev[i].bend14 == 8192)
                sawBendCenter = 1;
            if (ev_cc_is(&ev[i], 1, 6, 0)) sawMcmDisable = 1;
        }
        if (!sawNoteOff || !sawBendCenter || !sawMcmDisable) deactivateOk = 0;
    }
    check(deactivateOk, "MO2d deactivate: Note-Off + Bend center + MCM disable", "CC6=0 on Ch 1");
    check(pl_mpe_out_active_voice_count(m) == 0 && pl_mpe_out_clipped_voice_count(m) == 0,
          "MO2e telemetry reset after deactivate", "0/0");

    /* Re-entering emits the handshake again (no voices active). */
    f.nVoices = 0;
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    {
        int reOk = (n == 11);
        for (i = 0; reOk && i < 11; ++i) {
            /* Bend range 24 was set above and persists across deactivate. */
            const int wantVal = (i == 7) ? 24 : expVal[i];
            if (!ev_cc_is(&ev[i], expCh[i], expCc[i], wantVal)) reOk = 0;
        }
        check(reOk, "MO2f re-entry handshake emitted again", "11 handshake events, CC6=24");
    }
    pl_mpe_out_destroy(&m);
}

/* --- MO3: Multi-voice MPE accuracy, ordering & note switches -------------- */

static void test_mo3(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    static const int baseNote[4] = {48, 52, 55, 60};
    static const float cents[4] = {-15.0f, 0.0f, 22.0f, 135.0f};
    static const float formant[4] = {-25.0f, 0.0f, 25.0f, 50.0f};
    static const int expCc74[4] = {33, 64, 96, 127};
    int v, i, n;
    int orderOk = 1, pitchOk = 1, ccOk = 1, channelsOk = 1;
    int legatoOk = 1;
    float maxErrCents = 0.0f;

    printf("\n[MO3] Multi-Voice MPE Accuracy, Ordering & Note Switches\n");
    check(m != NULL, "MO3 create", NULL);
    if (m == NULL) return;

    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 0);
    f.nVoices = 0;
    pl_mpe_out_reset(m);
    /* Burn the handshake so the note block is 12 clean events. */
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    if (n != 11) orderOk = 0;

    f.nVoices = 4;
    for (v = 0; v < 4; ++v)
        voice_set(&f, v, 1, baseNote[v], (float)baseNote[v] + cents[v] / 100.0f, formant[v]);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);

    for (v = 0; v < 4; ++v) {
        const int ch = 2 + v;
        const int bendIdx = find_event_idx(ev, n, PL_MIDI_PITCH_BEND, ch, -1);
        int cc74Idx = -1;
        int noteIdx = find_event_idx(ev, n, PL_MIDI_NOTE_ON, ch, -1);
        const int pressIdx = find_event_idx(ev, n, PL_MIDI_CHANNEL_PRESSURE, ch, -1);
        for (i = 0; i < n; ++i) {
            if (ev[i].type == PL_MIDI_CC && ev[i].channel == ch && ev[i].note == 74) {
                cc74Idx = i;
                if (ev[i].velocity != expCc74[v]) ccOk = 0;
            }
        }
        if (bendIdx < 0 || cc74Idx < 0 || noteIdx < 0 || pressIdx < 0 ||
            !(bendIdx < cc74Idx && cc74Idx < noteIdx && noteIdx < pressIdx))
            orderOk = 0;
        if (noteIdx < 0 || ev[noteIdx].note != baseNote[v]) channelsOk = 0;
        if (bendIdx >= 0) {
            const double decoded =
                (double)baseNote[v] + ((double)(ev[bendIdx].bend14 - 8192) / 8192.0) * 48.0;
            const double want = (double)baseNote[v] + (double)cents[v] / 100.0;
            const float err = (float)fabs(decoded - want) * 100.0f;
            if (err > maxErrCents) maxErrCents = err;
            if (err > 1.5f) pitchOk = 0;
        }
        if (!(ev[noteIdx].velocity > 0)) pitchOk = 0;
    }
    check(orderOk, "MO3a PITCH_BEND -> CC74 -> NOTE_ON -> CHANNEL_PRESSURE",
          "per member channel 2..5");
    check(channelsOk, "MO3b voices emitted on Ch 2..5", "channels 2..5 allocated in order");
    check(ccOk, "MO3c CC74 values 33/64/96/127", "-25/0/+25/+50 % formant");
    {
        char detail[96];
        snprintf(detail, sizeof(detail), "max error %.2f cents (<= 1.5)", (double)maxErrCents);
        check(pitchOk, "MO3d decoded pitch within 1.5 cents @ +/-48 st", detail);
    }

    /* Chord switch C3 -> G2 without onset: unified MPE legato keeps the
     * original Note-Ons alive and tracks -5 st via pitch bend. */
    for (v = 0; v < 4; ++v)
        voice_set(&f, v, 1, baseNote[v] - 5, (float)(baseNote[v] - 5) + cents[v] / 100.0f,
                  formant[v]);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    {
        const int noEdges =
            (count_type(ev, n, PL_MIDI_NOTE_ON) == 0 && count_type(ev, n, PL_MIDI_NOTE_OFF) == 0);
        int pitchTrackOk = 1;
        for (v = 0; v < 4; ++v) {
            const int ch = 2 + v;
            const double want = (double)baseNote[v] - 5.0 + (double)cents[v] / 100.0;
            int bend14 = 8192;
            const int seen = last_bend_on_ch(ev, n, ch, &bend14);
            const double decoded = (double)baseNote[v] + ((double)(bend14 - 8192) / 8192.0) * 48.0;
            if (!seen || fabs(decoded - want) * 100.0 > 1.5) pitchTrackOk = 0;
        }
        if (!noEdges || !pitchTrackOk) legatoOk = 0;
        check(legatoOk, "MO3e legato: chord switch emits 0 edges, bends -5 st",
              "unified MPE legato, no retrigger");
    }
    check(pl_mpe_out_active_voice_count(m) == 4 && pl_mpe_out_clipped_voice_count(m) == 0,
          "MO3f telemetry 4 active / 0 clipped", "4 voices");
    pl_mpe_out_destroy(&m);
}

/* --- MO4: 16-voice MPE clipping & recovery -------------------------------- */

static void test_mo4(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    OpenTracker ot;
    int v, i, n;
    int channelsMask = 0;
    int clipOk = 1;
    int zeroCh1Notes = 1;
    int releaseOk = 1;

    printf("\n[MO4] 16-Voice MPE Clipping & Recovery\n");
    check(m != NULL, "MO4 create", NULL);
    if (m == NULL) return;

    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 0);
    f.nVoices = 16;
    for (v = 0; v < 16; ++v)
        voice_set(&f, v, 1, 40 + v, (float)(40 + v), 0.0f);

    ot_reset(&ot);
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    for (i = 0; i < n; ++i) {
        ot_apply(&ot, &ev[i]);
        if (ev[i].type == PL_MIDI_NOTE_ON && ev[i].velocity > 0) {
            if (ev[i].channel == 1) zeroCh1Notes = 0;
            if (ev[i].channel >= 2 && ev[i].channel <= 16) channelsMask |= (1 << ev[i].channel);
        }
    }
    if (channelsMask != 0x1FFFC) clipOk = 0;
    if (find_event_idx(ev, n, PL_MIDI_NOTE_ON, -1, 55) >= 0)
        clipOk = 0; /* slot 15 (highest voice) is the clipped one */
    check(zeroCh1Notes, "MO4a zero notes on Ch 1 (master)", "no Note-On on Ch 1");
    check(clipOk && ot_open_count(&ot) == 15 && pl_mpe_out_active_voice_count(m) == 15 &&
              pl_mpe_out_clipped_voice_count(m) == 1,
          "MO4b 15 open notes on Ch 2..16, 15 active / 1 clipped", "voice 16 clipped");

    /* Release voice 0: frees Ch 2, which the clipped voice 15 takes. */
    f.voice[0].active = 0;
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    {
        int offIdx = find_event_idx(ev, n, PL_MIDI_NOTE_OFF, 2, 40);
        int onIdx = find_event_idx(ev, n, PL_MIDI_NOTE_ON, 2, 55);
        if (offIdx < 0 || onIdx < 0 || !(offIdx < onIdx)) releaseOk = 0;
        for (i = 0; i < n; ++i)
            ot_apply(&ot, &ev[i]);
    }
    check(releaseOk, "MO4c releasing one voice lets the 16th play", "Ch 2 freed and reused");
    check(pl_mpe_out_active_voice_count(m) == 15 && pl_mpe_out_clipped_voice_count(m) == 0 &&
              ot_open_count(&ot) == 15,
          "MO4d clipped clears to 0, 15 clean notes", "15 active / 0 clipped");

    /* Release all remaining voices: strict pairing, zero stuck notes. */
    for (v = 0; v < 16; ++v)
        f.voice[v].active = 0;
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    for (i = 0; i < n; ++i)
        ot_apply(&ot, &ev[i]);
    check(ot_open_count(&ot) == 0 && ot.negative == 0 && ot.totalOn == ot.totalOff &&
              pl_mpe_out_active_voice_count(m) == 0 && pl_mpe_out_clipped_voice_count(m) == 0,
          "MO4e release all: zero stuck notes, 1:1 pairing", "open 0 / no negative");
    pl_mpe_out_destroy(&m);
}

/* --- MO5: Standard poly MIDI on Ch 1 --------------------------------------- */

static void test_mo5(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    int v, i, n;
    int ccOrBend = 0;
    int ch1Only = 1;

    printf("\n[MO5] Standard Poly MIDI (Voices MIDI)\n");
    check(m != NULL, "MO5 create", NULL);
    if (m == NULL) return;

    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MIDI, 0);
    f.nVoices = 16;
    for (v = 0; v < 16; ++v)
        voice_set(&f, v, 1, 48 + v, (float)(48 + v), 0.0f);
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    for (i = 0; i < n; ++i) {
        if (ev[i].type == PL_MIDI_CC || ev[i].type == PL_MIDI_CHANNEL_PRESSURE ||
            ev[i].type == PL_MIDI_PITCH_BEND)
            ccOrBend = 1;
        if (ev[i].channel != 1) ch1Only = 0;
    }
    check(n == 16 && count_type(ev, n, PL_MIDI_NOTE_ON) == 16 && ch1Only,
          "MO5a all 16 voices on Ch 1", "16 Note-Ons on Channel 1");
    check(ccOrBend == 0 && pl_mpe_out_active_voice_count(m) == 16 &&
              pl_mpe_out_clipped_voice_count(m) == 0,
          "MO5b zero pitch-bend/CC, clipped 0, active 16", "standard polyphonic MIDI");
    pl_mpe_out_destroy(&m);

    /* Duplicate unison notes: refcounted 1:1 Note-On/Off pairing. */
    m = pl_mpe_out_create();
    if (m == NULL) {
        check(0, "MO5 create2", NULL);
        return;
    }
    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MIDI, 0);
    f.nVoices = 2;
    voice_set(&f, 0, 1, 60, 60.0f, 0.0f);
    voice_set(&f, 1, 1, 60, 60.0f, 0.0f);
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    check(n == 1 && ev[0].type == PL_MIDI_NOTE_ON && ev[0].note == 60 && ev[0].channel == 1,
          "MO5c duplicate unison note emits exactly 1 Note-On", "v=0 and v=1 on C4");
    f.voice[0].active = 0;
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    check(n == 0, "MO5d releasing v=0 emits 0 Note-Off", "refcount 2 -> 1");
    f.voice[1].active = 0;
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    check(n == 1 && ev[0].type == PL_MIDI_NOTE_OFF && ev[0].note == 60 && ev[0].channel == 1,
          "MO5e releasing v=1 emits exactly 1 Note-Off", "refcount 1 -> 0, strict pairing");
    pl_mpe_out_destroy(&m);
}

/* --- MO6: Hangover, panic & RT-Guard --------------------------------------- */

static void test_mo6(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    int i, n;
    int earlyOffs = 0;
    int lateOffs = 0;

    printf("\n[MO6] Hangover, Panic & RT-Guard\n");
    check(m != NULL, "MO6 create", NULL);
    if (m == NULL) return;

    /* Hangover: audio-gated silence releases after >= 150 ms. */
    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 1);
    f.voiced = 1;
    f.rms = 0.25f;
    f.nVoices = 2;
    voice_set(&f, 0, 1, 60, 60.0f, 0.0f);
    voice_set(&f, 1, 1, 64, 64.0f, 0.0f);
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    (void)n;

    f.voiced = 0;
    f.rms = 0.0f;
    for (i = 0; i < 14; ++i) {
        n = pl_mpe_out_process(m, &f, 0.010f, ev, 128);
        earlyOffs += count_type(ev, n, PL_MIDI_NOTE_OFF);
    }
    for (i = 0; i < 3; ++i) {
        n = pl_mpe_out_process(m, &f, 0.010f, ev, 128);
        lateOffs += count_type(ev, n, PL_MIDI_NOTE_OFF);
    }
    check(earlyOffs == 0 && lateOffs == 2 && pl_mpe_out_active_voice_count(m) == 0,
          "MO6a audio-gated silence releases after >= 150 ms",
          "no release at 140 ms, 2 Note-Offs by 170 ms");

    /* Panic on all 16 channels in Voices (MPE). */
    pl_mpe_out_destroy(&m);
    m = pl_mpe_out_create();
    if (m == NULL) {
        check(0, "MO6 create2", NULL);
        return;
    }
    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 0);
    f.nVoices = 2;
    voice_set(&f, 0, 1, 60, 60.0f, 0.0f);
    voice_set(&f, 1, 1, 64, 64.0f, 0.0f);
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    (void)n;
    n = pl_mpe_out_panic(m, ev, 96);
    {
        int ch, allOffOk = 1;
        int allNotes = 0, allSound = 0, bend = 0, bendCenter = 0;
        if (n != 48) allOffOk = 0;
        for (ch = 1; ch <= 16; ++ch) {
            int sawN = 0, sawS = 0, sawB = 0;
            for (i = 0; i < n; ++i) {
                if (ev[i].channel != ch) continue;
                if (ev[i].type == PL_MIDI_ALL_NOTES_OFF) {
                    sawN = 1;
                    ++allNotes;
                } else if (ev[i].type == PL_MIDI_ALL_SOUND_OFF) {
                    sawS = 1;
                    ++allSound;
                } else if (ev[i].type == PL_MIDI_PITCH_BEND) {
                    sawB = 1;
                    ++bend;
                    if (ev[i].bend14 == 8192) ++bendCenter;
                }
            }
            if (!sawN || !sawS || !sawB) allOffOk = 0;
        }
        check(allOffOk && allNotes == 16 && allSound == 16 && bend == 16 && bendCenter == 16,
              "MO6b panic: All-Notes-Off + All-Sound-Off + Bend 8192", "Ch 1..16, 48 events");
    }
    check(pl_mpe_out_active_voice_count(m) == 0 && pl_mpe_out_clipped_voice_count(m) == 0,
          "MO6c panic leaves 0 open notes", "telemetry 0/0");

    /* Re-entering after panic re-announces the MPE handshake (zone reset). */
    f.nVoices = 0;
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 128);
    check(n == 11, "MO6d panic resets zone, handshake re-emitted", "11 handshake events");

    /* Full process loop under the RT guard: 0 allocations/locks. */
    {
        PL_MpeFrame rf;
        int iter;
        pl_mpe_out_reset(m);
        frame_default(&rf, PL_MIDI_OUT_MODE_VOICES_MPE, 1);
        rf.nVoices = 16;
        for (i = 0; i < 16; ++i)
            voice_set(&rf, i, 1, 36 + i, (float)(36 + i) + 0.25f, (float)((i * 7) % 101 - 50));
        pl_rt_guard_reset();
        pl_rt_guard_enter("mo6 mpe process");
        for (iter = 0; iter < 200; ++iter) {
            rf.mode = (iter % 40 < 20) ? PL_MIDI_OUT_MODE_VOICES_MPE : PL_MIDI_OUT_MODE_VOICES_MIDI;
            if ((iter % 13) == 0) {
                n = pl_mpe_out_deactivate(m, ev, 128);
            } else if ((iter % 29) == 0) {
                n = pl_mpe_out_panic(m, ev, 96);
            } else {
                n = pl_mpe_out_process(m, &rf, 0.00533f, ev, 128);
            }
            (void)n;
        }
        pl_rt_guard_exit();
        check(pl_rt_guard_violation_count() == 0 && pl_rt_guard_lock_count() == 0,
              "MO6e RT-Guard: 0 alloc/free/lock violations in process loop", "200 iterations");
    }
    pl_mpe_out_destroy(&m);
}

/* --- MO7: PL_Instance end-to-end ------------------------------------------ */

typedef struct {
    int noteOnMember;
    int noteOnMaster;
    int noteOffMember;
    int cc74Member;
    int bendMember;
    int mcmEnableCount;
    int firstHandshakeBlock;
    int firstMemberNoteBlock;
    unsigned int channelsUsed;
} EvStats;

static void stats_reset(EvStats* s)
{
    memset(s, 0, sizeof(*s));
    s->firstHandshakeBlock = -1;
    s->firstMemberNoteBlock = -1;
}

static void stats_apply(EvStats* s, const PL_MidiEvent* e, int blockIdx)
{
    if (e->type == PL_MIDI_NOTE_ON && e->velocity > 0) {
        if (e->channel == 1) {
            ++s->noteOnMaster;
        } else if (e->channel >= 2 && e->channel <= 16) {
            ++s->noteOnMember;
            s->channelsUsed |= (1u << e->channel);
            if (s->firstMemberNoteBlock < 0) s->firstMemberNoteBlock = blockIdx;
        }
    } else if (e->type == PL_MIDI_NOTE_OFF) {
        if (e->channel >= 2 && e->channel <= 16) ++s->noteOffMember;
    } else if (e->type == PL_MIDI_PITCH_BEND) {
        if (e->channel >= 2 && e->channel <= 16) ++s->bendMember;
    } else if (e->type == PL_MIDI_CC) {
        if (e->channel >= 2 && e->note == 74) ++s->cc74Member;
        if (e->channel == 1 && e->note == 6 && e->velocity == 15) {
            ++s->mcmEnableCount;
            if (s->firstHandshakeBlock < 0) s->firstHandshakeBlock = blockIdx;
        }
    }
}

static int instance_dropped_total(PL_Instance* inst)
{
    int k;
    unsigned long long total = 0;
    for (k = 0; k < (int)PL_EVENT_COUNT; ++k)
        total += pl_instance_dropped_events(inst, (PL_EventKind)k);
    return total > 0ull ? 1 : 0;
}

static void test_mo7_satb(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    EvStats stats;
    float inBuf[MO_BLK], outBuf[MO_BLK];
    PL_MidiOutEvent evs[PL_INSTANCE_MAX_OUT_EVENTS];
    double phase = 0.0;
    int pos = 0, blkIdx = 0;
    const int total = (int)(1.6 * (double)MO_SR);
    PL_UiState ui;

    printf("\n[MO7a] PL_Instance Scale SATB 4v (Voices MPE)\n");
    init_param_block(&pb);
    pb.value[PL_PARAM_ENGINE_MOTOR] = 3.0f;
    pb.value[PL_PARAM_PITCH_SOURCE] = 4.0f;
    pb.value[PL_PARAM_HARMONY_KEY] = 0.0f;
    pb.value[PL_PARAM_HARMONY_SCALE] = 0.0f;
    pb.value[PL_PARAM_HARMONY_VOICING] = 10.0f;
    pb.value[PL_PARAM_HARMONY_TRACK] = 100.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 8.0f;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
    pb.value[PL_PARAM_MIDI_OUT_MODE] = 2.0f;
    pb.value[PL_PARAM_MPE_OUT_BEND_RANGE] = 48.0f;

    inst = pl_instance_create();
    if (inst == NULL) {
        check(0, "MO7a create", NULL);
        return;
    }
    pl_instance_prepare(inst, (double)MO_SR, MO_BLK, 1, 1, &pb);
    pl_instance_service(inst);
    pl_instance_service(inst);
    stats_reset(&stats);

    while (pos + MO_BLK <= total) {
        int nEv, i;
        fill_sine(inBuf, MO_BLK, 440.0, 0.30f, &phase);
        nEv = run_instance_block(inst, &pb, inBuf, outBuf, MO_BLK, evs, PL_INSTANCE_MAX_OUT_EVENTS);
        for (i = 0; i < nEv; ++i)
            stats_apply(&stats, &evs[i].event, blkIdx);
        ++blkIdx;
        pos += MO_BLK;
    }
    pl_instance_get_ui(inst, &ui);
    {
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "handshake@%d firstNote@%d memberOn=%d masterOn=%d "
                 "channels=0x%X active=%d clipped=%d",
                 stats.firstHandshakeBlock, stats.firstMemberNoteBlock, stats.noteOnMember,
                 stats.noteOnMaster, stats.channelsUsed, ui.midiOutActiveVoices,
                 ui.midiOutClippedVoices);
        check(stats.mcmEnableCount >= 1 && stats.firstHandshakeBlock > 0,
              "MO7a1 MPE handshake arrives via PL_MidiDelay", detail);
    }
    check(stats.noteOnMember > 0 && stats.noteOnMaster == 0 && stats.bendMember > 0 &&
              stats.cc74Member > 0,
          "MO7a2 MPE member notes/bends/CC74, none on Ch 1", "4-voice SATB output");
    check((stats.channelsUsed & ~0x3Cu) == 0u && ui.midiOutActiveVoices >= 3 &&
              ui.midiOutClippedVoices == 0,
          "MO7a3 SATB uses channels 2..5, active >= 3, clipped 0", "member channels 2..5");
    check(!instance_dropped_total(inst), "MO7a4 zero dropped events (delay/midi-out/midi-in)",
          "0 drops");
    pl_instance_destroy(&inst);
}

static void test_mo7_custom_choir(int blk)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    EvStats stats;
    float inBuf[1024], outBuf[1024];
    PL_MidiOutEvent evs[PL_INSTANCE_MAX_OUT_EVENTS];
    double phase = 0.0;
    int k, pos = 0, blkIdx = 0;
    const int total = (int)(1.8 * (double)MO_SR);
    PL_UiState ui;
    char id[48], detail[192];

    init_param_block(&pb);
    pb.value[PL_PARAM_ENGINE_MOTOR] = 3.0f;
    pb.value[PL_PARAM_PITCH_SOURCE] = 4.0f;
    pb.value[PL_PARAM_HARMONY_KEY] = 0.0f;
    pb.value[PL_PARAM_HARMONY_SCALE] = 0.0f;
    pb.value[PL_PARAM_HARMONY_VOICING] = 15.0f; /* Custom Choir */
    pb.value[PL_PARAM_HARMONY_TRACK] = 100.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 16.0f;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
    pb.value[PL_PARAM_MIDI_OUT_MODE] = 2.0f;
    pb.value[PL_PARAM_MPE_OUT_BEND_RANGE] = 48.0f;
    for (k = 0; k < 16; ++k)
        pb.value[pl_params_harmony_slot_id(k)] = (float)(1 + (k % 5));

    inst = pl_instance_create();
    if (inst == NULL) {
        check(0, "MO7b create", NULL);
        return;
    }
    pl_instance_prepare(inst, (double)MO_SR, blk, 1, 1, &pb);
    pl_instance_service(inst);
    pl_instance_service(inst);
    stats_reset(&stats);

    while (pos + blk <= total) {
        int nEv, i;
        fill_sine(inBuf, blk, 440.0, 0.30f, &phase);
        nEv = run_instance_block(inst, &pb, inBuf, outBuf, blk, evs, PL_INSTANCE_MAX_OUT_EVENTS);
        for (i = 0; i < nEv; ++i)
            stats_apply(&stats, &evs[i].event, blkIdx);
        ++blkIdx;
        pos += blk;
    }
    pl_instance_get_ui(inst, &ui);

    snprintf(id, sizeof(id), "MO7b blk=%d 16-voice Custom Choir", blk);
    snprintf(detail, sizeof(detail), "active=%d clipped=%d memberOn=%d channels=0x%X drops=%d",
             ui.midiOutActiveVoices, ui.midiOutClippedVoices, stats.noteOnMember,
             stats.channelsUsed, instance_dropped_total(inst));
    check(ui.midiOutActiveVoices == 15 && ui.midiOutClippedVoices == 1 && stats.noteOnMember > 0 &&
              stats.noteOnMaster == 0 && stats.channelsUsed == 0x1FFFCu,
          "MO7b1 telemetry 15 active / 1 clipped, Ch 2..16", detail);
    check(stats.mcmEnableCount >= 1 && stats.firstHandshakeBlock > 0 && stats.bendMember > 0 &&
              stats.cc74Member > 0,
          "MO7b2 MPE handshake/bend/CC74 via delay", "latency-aligned events");
    check(!instance_dropped_total(inst), "MO7b3 zero dropped events across this block size",
          "0 drops");
    pl_instance_destroy(&inst);
}

static void test_mo7_fixed_stack(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    EvStats stats;
    float inBuf[MO_BLK], outBuf[MO_BLK];
    PL_MidiOutEvent evs[PL_INSTANCE_MAX_OUT_EVENTS];
    double phase = 0.0;
    int pos = 0, blkIdx = 0;
    const int total = (int)(1.8 * (double)MO_SR);
    PL_UiState ui;

    printf("\n[MO7c] PL_Instance Fixed Stack (Voices MPE)\n");
    init_param_block(&pb);
    pb.value[PL_PARAM_ENGINE_MOTOR] = 3.0f;
    pb.value[PL_PARAM_PITCH_SOURCE] = 6.0f; /* Fixed Stack */
    pb.value[PL_PARAM_STACK_SLOT_1] = 0.0f;
    pb.value[PL_PARAM_STACK_SLOT_2] = 4.0f;
    pb.value[PL_PARAM_STACK_SLOT_3] = 7.0f;
    pb.value[PL_PARAM_STACK_SLOT_4] = 12.0f;
    pb.value[PL_PARAM_STACK_FILL] = 0.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 4.0f;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
    pb.value[PL_PARAM_MIDI_OUT_MODE] = 2.0f;
    pb.value[PL_PARAM_MPE_OUT_BEND_RANGE] = 48.0f;

    inst = pl_instance_create();
    if (inst == NULL) {
        check(0, "MO7c create", NULL);
        return;
    }
    pl_instance_prepare(inst, (double)MO_SR, MO_BLK, 1, 1, &pb);
    pl_instance_service(inst);
    pl_instance_service(inst);
    stats_reset(&stats);

    while (pos + MO_BLK <= total) {
        int nEv, i;
        fill_sine(inBuf, MO_BLK, 440.0, 0.30f, &phase);
        nEv = run_instance_block(inst, &pb, inBuf, outBuf, MO_BLK, evs, PL_INSTANCE_MAX_OUT_EVENTS);
        for (i = 0; i < nEv; ++i)
            stats_apply(&stats, &evs[i].event, blkIdx);
        ++blkIdx;
        pos += MO_BLK;
    }
    pl_instance_get_ui(inst, &ui);
    {
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "memberOn=%d masterOn=%d handshake=%d bend=%d cc74=%d "
                 "active=%d",
                 stats.noteOnMember, stats.noteOnMaster, stats.firstHandshakeBlock,
                 stats.bendMember, stats.cc74Member, ui.midiOutActiveVoices);
        check(stats.mcmEnableCount >= 1 && stats.firstHandshakeBlock > 0 &&
                  stats.noteOnMember > 0 && stats.noteOnMaster == 0 && stats.bendMember > 0 &&
                  stats.cc74Member > 0 && ui.midiOutActiveVoices >= 1 &&
                  ui.midiOutClippedVoices == 0,
              "MO7c1 Fixed Stack emits MPE events on member channels", detail);
    }
    check(!instance_dropped_total(inst), "MO7c2 zero dropped events", "bounded buffers");
    pl_instance_destroy(&inst);
}

static void test_mo7_freeze(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    EvStats stats;
    float inBuf[MO_BLK], outBuf[MO_BLK];
    PL_MidiOutEvent evs[PL_INSTANCE_MAX_OUT_EVENTS];
    double phase = 0.0;
    int pos, blkIdx = 0;
    int sawFrozen = 0;
    PL_UiState ui;

    printf("\n[MO7d] PL_Instance Audio Freeze (Voices MPE)\n");
    init_param_block(&pb);
    pb.value[PL_PARAM_ENGINE_MOTOR] = 3.0f;
    pb.value[PL_PARAM_PITCH_SOURCE] = 4.0f;
    pb.value[PL_PARAM_HARMONY_KEY] = 0.0f;
    pb.value[PL_PARAM_HARMONY_SCALE] = 0.0f;
    pb.value[PL_PARAM_HARMONY_VOICING] = 10.0f; /* SATB */
    pb.value[PL_PARAM_HARMONY_TRACK] = 100.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 8.0f;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
    pb.value[PL_PARAM_MIDI_OUT_MODE] = 2.0f;
    pb.value[PL_PARAM_MPE_OUT_BEND_RANGE] = 48.0f;

    inst = pl_instance_create();
    if (inst == NULL) {
        check(0, "MO7d create", NULL);
        return;
    }
    pl_instance_prepare(inst, (double)MO_SR, MO_BLK, 1, 1, &pb);
    pl_instance_service(inst);
    pl_instance_service(inst);
    stats_reset(&stats);

    /* Warm-up + capture + commit while the 440 Hz tone is present. */
    pos = 0;
    {
        int holdOn = 0;
        int holdOff = 0;
        while (pos < (int)(0.7 * (double)MO_SR)) {
            int nEv, i;
            fill_sine(inBuf, MO_BLK, 440.0, 0.30f, &phase);
            if (!holdOn && pos >= (int)(0.35 * (double)MO_SR)) {
                pl_instance_freeze_ui_hold(inst, 1);
                holdOn = 1;
            }
            if (!holdOff && pos >= (int)(0.60 * (double)MO_SR)) {
                pl_instance_freeze_ui_hold(inst, 0);
                holdOff = 1;
            }
            nEv = run_instance_block(inst, &pb, inBuf, outBuf, MO_BLK, evs,
                                     PL_INSTANCE_MAX_OUT_EVENTS);
            for (i = 0; i < nEv; ++i)
                stats_apply(&stats, &evs[i].event, blkIdx);
            ++blkIdx;
            pos += MO_BLK;
        }
    }
    /* Let the captured loop commit, then run silence for > 150 ms. */
    while (pos < (int)(1.25 * (double)MO_SR)) {
        int nEv, i;
        memset(inBuf, 0, sizeof(inBuf));
        nEv = run_instance_block(inst, &pb, inBuf, outBuf, MO_BLK, evs, PL_INSTANCE_MAX_OUT_EVENTS);
        for (i = 0; i < nEv; ++i)
            stats_apply(&stats, &evs[i].event, blkIdx);
        ++blkIdx;
        pos += MO_BLK;
    }
    pl_instance_get_ui(inst, &ui);
    sawFrozen = (ui.freezeState == PL_FREEZE_STATE_FROZEN) ? 1 : 0;
    {
        char detail[192];
        snprintf(detail, sizeof(detail),
                 "freezeState=%d capturedF0=%.1f active=%d clipped=%d "
                 "memberOn=%d",
                 ui.freezeState, (double)ui.freezeCapturedF0, ui.midiOutActiveVoices,
                 ui.midiOutClippedVoices, stats.noteOnMember);
        check(sawFrozen && ui.freezeCapturedF0 > 20.0f, "MO7d1 Audio Freeze captured and frozen",
              detail);
        check(stats.mcmEnableCount >= 1 && stats.firstHandshakeBlock > 0 &&
                  stats.noteOnMember > 0 && stats.noteOnMaster == 0 &&
                  ui.midiOutActiveVoices >= 1 && ui.midiOutClippedVoices == 0,
              "MO7d2 frozen vowel keeps MPE voices alive after 200 ms silence", detail);
    }
    check(!instance_dropped_total(inst), "MO7d3 zero dropped events", "freeze integration");
    pl_instance_destroy(&inst);
}

/* --- MO8: Unified legato, onsets, bend rail, pressure, cold start -------- */

static void test_mo8_sweep_free(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    int i, n;
    int noteOns = 0, noteOffs = 0;
    int pitchOk = 1;
    float maxErr = 0.0f;
    int started = 0;
    int t;

    printf("\n[MO8a] Continuous 12-Semitone Sweep (Free mode, targetNote=-1)\n");
    if (m == NULL) {
        check(0, "MO8a create", "pl_mpe_out_create failed");
        return;
    }

    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 0);
    f.nVoices = 0;
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128); /* handshake */
    (void)n;

    /* First voiced frame at pitch 60: MPE Note-On fires immediately (0 ms
     * confirmation wait; Pitch Bend tracks continuously from frame 1). */
    f.nVoices = 1;
    voice_set(&f, 0, 1, -1, 60.0f, 0.0f);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    for (i = 0; i < n; ++i) {
        if (ev[i].type == PL_MIDI_NOTE_ON && ev[i].velocity > 0) {
            ++noteOns;
            if (ev[i].note == 60) started = 1;
        }
    }
    check(started && noteOns == 1, "MO8a1 Free-mode Note-On on first voiced frame (0 ms)",
          "no 15 ms confirmation wait, note 60");

    for (t = 1; t <= 120; ++t) {
        const float cont = 60.0f + 0.1f * (float)t;
        int bend14 = 8192;
        voice_set(&f, 0, 1, -1, cont, 0.0f);
        n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
        for (i = 0; i < n; ++i) {
            if (ev[i].type == PL_MIDI_NOTE_ON && ev[i].velocity > 0) ++noteOns;
            if (ev[i].type == PL_MIDI_NOTE_OFF) ++noteOffs;
        }
        if (!last_bend_on_ch(ev, n, 2, &bend14)) continue;
        {
            const double decoded = 60.0 + ((double)(bend14 - 8192) / 8192.0) * 48.0;
            const float err = (float)fabs(decoded - (double)cont) * 100.0f;
            if (err > maxErr) maxErr = err;
            if (err > 1.5f) pitchOk = 0;
        }
    }
    {
        char detail[96];
        snprintf(detail, sizeof(detail), "noteOn=%d noteOff=%d maxErr=%.2f ct", noteOns, noteOffs,
                 (double)maxErr);
        check(noteOns == 1 && noteOffs == 0 && pitchOk,
              "MO8a2 sweep +12 st: 1 Note-On, 0 retriggers, bend <= 1.5 ct", detail);
    }
    pl_mpe_out_destroy(&m);
}

static void test_mo8_sweep_harmony(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    int i, n;
    int noteOns = 0, noteOffs = 0;
    int pitchOk = 1;
    float maxErr = 0.0f;
    int t;

    printf("\n[MO8b] Continuous 12-Semitone Sweep (Harmony mode, targetNote>=0)\n");
    if (m == NULL) {
        check(0, "MO8b create", "pl_mpe_out_create failed");
        return;
    }

    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 0);
    f.nVoices = 0;
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128); /* handshake */
    (void)n;
    f.nVoices = 1;
    voice_set(&f, 0, 1, 60, 60.0f, 0.0f);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    for (i = 0; i < n; ++i)
        if (ev[i].type == PL_MIDI_NOTE_ON && ev[i].velocity > 0) ++noteOns;
    check(noteOns == 1, "MO8b1 Harmony start emits 1 Note-On at targetNote 60",
          "discrete target start");

    /* Harmony target follows the pitch (+1 note per semitone) with onset=0. */
    for (t = 1; t <= 120; ++t) {
        const float cont = 60.0f + 0.1f * (float)t;
        const int target = 60 + (int)floorf(0.1f * (float)t + 0.5f);
        int bend14 = 8192;
        voice_set(&f, 0, 1, target, cont, 0.0f);
        n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
        for (i = 0; i < n; ++i) {
            if (ev[i].type == PL_MIDI_NOTE_ON && ev[i].velocity > 0) ++noteOns;
            if (ev[i].type == PL_MIDI_NOTE_OFF) ++noteOffs;
        }
        if (!last_bend_on_ch(ev, n, 2, &bend14)) continue;
        {
            const double decoded = 60.0 + ((double)(bend14 - 8192) / 8192.0) * 48.0;
            const float err = (float)fabs(decoded - (double)cont) * 100.0f;
            if (err > maxErr) maxErr = err;
            if (err > 1.5f) pitchOk = 0;
        }
    }
    {
        char detail[96];
        snprintf(detail, sizeof(detail), "noteOn=%d noteOff=%d maxErr=%.2f ct", noteOns, noteOffs,
                 (double)maxErr);
        check(noteOns == 1 && noteOffs == 0 && pitchOk,
              "MO8b2 target-note changes do not retrigger; bend <= 1.5 ct", detail);
    }
    pl_mpe_out_destroy(&m);
}

static void test_mo8_onset_retrigger(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    int i, n;

    printf("\n[MO8c] Genuine Onset Retrigger & 25 ms Refractory Guard\n");
    if (m == NULL) {
        check(0, "MO8c create", "pl_mpe_out_create failed");
        return;
    }

    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 0);
    f.nVoices = 0;
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128); /* handshake */
    (void)n;
    f.nVoices = 1;
    voice_set(&f, 0, 1, 60, 60.0f, 0.0f);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128); /* start 60 */
    check(find_event_idx(ev, n, PL_MIDI_NOTE_ON, 2, 60) >= 0, "MO8c1 start Note-On 60",
          "baseline note");

    /* Immediate onset (< 25 ms) must NOT retrigger: bend tracks +7 st. */
    {
        int bend14 = 8192;
        int seen = 0;
        for (i = 0; i < 2; ++i) {
            voice_set(&f, 0, 1, 67, 67.0f, 0.0f);
            f.onset = 1;
            n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
            if (count_type(ev, n, PL_MIDI_NOTE_ON) != 0 ||
                count_type(ev, n, PL_MIDI_NOTE_OFF) != 0) {
                check(0, "MO8c2 <25 ms onset suppressed", "double-trigger occurred");
                pl_mpe_out_destroy(&m);
                return;
            }
            if (last_bend_on_ch(ev, n, 2, &bend14)) seen = 1;
        }
        {
            const double decoded = 60.0 + ((double)(bend14 - 8192) / 8192.0) * 48.0;
            const float err = (float)fabs(decoded - 67.0) * 100.0f;
            check(seen && err <= 1.5f, "MO8c2 <25 ms onset suppressed, bend tracks +7 st",
                  "refractory guard active");
        }
    }

    /* Age the note past 25 ms, then retrigger on a genuine onset. */
    f.onset = 0;
    n = pl_mpe_out_process(m, &f, 0.015f, ev, 128);
    n = pl_mpe_out_process(m, &f, 0.015f, ev, 128);
    (void)n;
    voice_set(&f, 0, 1, 72, 72.0f, 0.0f);
    f.onset = 1;
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    {
        const int offIdx = find_event_idx(ev, n, PL_MIDI_NOTE_OFF, 2, 60);
        const int onIdx = find_event_idx(ev, n, PL_MIDI_NOTE_ON, 2, 72);
        const int pressIdx = find_event_idx(ev, n, PL_MIDI_CHANNEL_PRESSURE, 2, -1);
        int bendIdx = -1;
        for (i = 0; i < n; ++i)
            if (ev[i].type == PL_MIDI_PITCH_BEND && ev[i].channel == 2) {
                bendIdx = i;
                break;
            }
        check(offIdx >= 0 && bendIdx >= 0 && onIdx >= 0 && pressIdx >= 0 && offIdx < bendIdx &&
                  bendIdx < onIdx && onIdx < pressIdx,
              "MO8c3 onset retrigger: Note-Off -> Bend -> Note-On -> Pressure",
              "clean re-anchor to targetNote 72");
    }
    pl_mpe_out_destroy(&m);
}

static void test_mo8_bend_rail(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    int i, n;

    printf("\n[MO8d] Bend-Range Safety Rail Re-Anchor\n");
    if (m == NULL) {
        check(0, "MO8d create", "pl_mpe_out_create failed");
        return;
    }

    pl_mpe_out_set_bend_range(m, 2);
    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 0);
    f.nVoices = 0;
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128); /* handshake with range 2 */
    check(n == 11 && ev_cc_is(&ev[7], 2, 6, 2), "MO8d1 handshake announces bend range 2",
          "RPN0 CC6=2");
    f.nVoices = 1;
    voice_set(&f, 0, 1, 60, 60.0f, 0.0f);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128); /* start 60 */
    check(find_event_idx(ev, n, PL_MIDI_NOTE_ON, 2, 60) >= 0, "MO8d2 start Note-On 60", NULL);

    /* Slide +3 st: exceeds bend range 2 -> clean re-anchor to 63 at bend center. */
    voice_set(&f, 0, 1, 60, 63.0f, 0.0f);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128);
    {
        const int offIdx = find_event_idx(ev, n, PL_MIDI_NOTE_OFF, 2, 60);
        const int onIdx = find_event_idx(ev, n, PL_MIDI_NOTE_ON, 2, 63);
        int bendIdx = -1;
        int bend14 = 0;
        for (i = 0; i < n; ++i)
            if (ev[i].type == PL_MIDI_PITCH_BEND && ev[i].channel == 2) {
                bendIdx = i;
                bend14 = ev[i].bend14;
            }
        check(offIdx >= 0 && bendIdx >= 0 && onIdx >= 0 && offIdx < bendIdx && bendIdx < onIdx &&
                  abs(bend14 - 8192) <= 2,
              "MO8d3 +3 st with range 2 re-anchors to 63 at bend center",
              "no bend clamping at rail");
    }
    pl_mpe_out_destroy(&m);
}

static void test_mo8_pressure(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    int i, n;

    printf("\n[MO8e] Continuous Channel Pressure Envelope\n");
    if (m == NULL) {
        check(0, "MO8e create", "pl_mpe_out_create failed");
        return;
    }

    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 1); /* audio-gated */
    f.voiced = 1;
    f.rms = 0.5f; /* ~ -6 dBFS = ceiling -> pressure 127 */
    f.nVoices = 0;
    pl_mpe_out_reset(m);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128); /* handshake */
    (void)n;
    f.nVoices = 1;
    voice_set(&f, 0, 1, 60, 60.0f, 0.0f);
    n = pl_mpe_out_process(m, &f, 0.00533f, ev, 128); /* start with pressure 127 */
    {
        const int p0 = last_pressure_on_ch(ev, n, 2);
        const int noteIdx = find_event_idx(ev, n, PL_MIDI_NOTE_ON, 2, 60);
        const int pressIdx = find_event_idx(ev, n, PL_MIDI_CHANNEL_PRESSURE, 2, -1);
        check(p0 >= 125 && noteIdx >= 0 && pressIdx > noteIdx,
              "MO8e1 fresh Note-On immediately followed by Pressure ~127", "rms at ceiling");
    }

    /* Sweep RMS below the -48 dBFS floor in 24 steps. */
    {
        int prev = 128;
        int monotonic = 1;
        int steps = 0;
        int sawZero = 0;
        int maxStep = 0;
        for (i = 1; i <= 24; ++i) {
            const float t = (float)i / 24.0f;
            const float rms = 0.5f * powf(10.0f, (-58.0f * t) / 20.0f);
            f.rms = rms;
            n = pl_mpe_out_process(m, &f, 0.0055f, ev, 128);
            {
                const int p = last_pressure_on_ch(ev, n, 2);
                if (p >= 0) {
                    ++steps;
                    if (p > prev) monotonic = 0;
                    if (prev - p > maxStep) maxStep = prev - p;
                    prev = p;
                    if (p == 0) sawZero = 1;
                }
            }
        }
        check(steps >= 12 && monotonic && sawZero && maxStep <= 20,
              "MO8e2 RMS sweep steps Pressure 127 -> 0 monotonically",
              "smooth 5 ms cadence updates, zero below floor");
    }

    /* 5 ms cadence: 4 x 1.2 ms blocks accumulate, the 5th emits the change. */
    {
        int emittedEarly = 0;
        int emittedLate = 0;
        int t;
        /* Re-open the gate and establish a known pressure. */
        f.rms = 0.25f;
        n = pl_mpe_out_process(m, &f, 0.006f, ev, 128);
        (void)n;
        f.rms = 0.05f; /* clearly different pressure */
        for (t = 0; t < 4; ++t) {
            n = pl_mpe_out_process(m, &f, 0.0012f, ev, 128);
            emittedEarly += count_channel_pressure(ev, n, 2);
        }
        for (t = 0; t < 2 && emittedLate == 0; ++t) {
            n = pl_mpe_out_process(m, &f, 0.0012f, ev, 128);
            emittedLate += count_channel_pressure(ev, n, 2);
        }
        check(emittedEarly == 0 && emittedLate == 1, "MO8e3 pressure updates at 5 ms cadence",
              "no early emit, then one emit");
    }
    pl_mpe_out_destroy(&m);
}

static void test_mo8_cold_start(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[128];
    int i, n, t;

    printf("\n[MO8f] Cold-Start Silence Has No Phantom Chord\n");
    if (m == NULL) {
        check(0, "MO8f create", "pl_mpe_out_create failed");
        return;
    }

    /* Scale-like frames: audio-gated, input silent/unvoiced, but pool voices
     * flagged active (stale Voronoi/confirmation state). */
    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 1);
    f.voiced = 0;
    f.rms = 0.0f;
    f.nVoices = 4;
    for (i = 0; i < 4; ++i)
        voice_set(&f, i, 1, 60 + i, (float)(60 + i), 0.0f);
    pl_mpe_out_reset(m);
    {
        int noteOns = 0;
        for (t = 0; t < 20; ++t) { /* 20 x 10 ms = 200 ms of silence */
            n = pl_mpe_out_process(m, &f, 0.010f, ev, 128);
            noteOns += count_type(ev, n, PL_MIDI_NOTE_ON);
        }
        check(noteOns == 0, "MO8f1 200 ms silent scale frames emit 0 Note-Ons",
              "hangover initialized to 150 ms, gateActive required");
    }

    /* Once the gate opens, notes start normally. */
    f.voiced = 1;
    f.rms = 0.25f;
    n = pl_mpe_out_process(m, &f, 0.010f, ev, 128);
    check(count_type(ev, n, PL_MIDI_NOTE_ON) == 4, "MO8f2 gate open starts all 4 voices",
          "voiced + level gate");
    pl_mpe_out_destroy(&m);

    /* Fresh create (no explicit reset) behaves the same. */
    m = pl_mpe_out_create();
    if (m == NULL) return;
    f.voiced = 0;
    f.rms = 0.0f;
    {
        int noteOns = 0;
        for (t = 0; t < 20; ++t) {
            n = pl_mpe_out_process(m, &f, 0.010f, ev, 128);
            noteOns += count_type(ev, n, PL_MIDI_NOTE_ON);
        }
        check(noteOns == 0, "MO8f3 fresh create: 200 ms silence emits 0 Note-Ons",
              "runtime_reset hangover guard");
    }
    pl_mpe_out_destroy(&m);
}

/* --- MO9: Latency alignment & fast-attack envelope ------------------------ */

typedef struct {
    int latency;
    long long handshakeAbs;
    long long firstNoteOnAbs;
    int firstNoteOnVel;
    int firstNoteOnCh;
    int firstPressure;
    int pressureCount;
    int lastPressure;
    int pressureOutOfRange;
} Mo9Trace;

static void mo9_reset(Mo9Trace* t)
{
    memset(t, 0, sizeof(*t));
    t->latency = 0;
    t->handshakeAbs = -1;
    t->firstNoteOnAbs = -1;
    t->firstNoteOnCh = -1;
    t->firstPressure = -1;
    t->lastPressure = -1;
}

static int mo9_run(int motor, int fftIdx, int src, int ref, int det, int prof, float minHz,
                   int midiMode, double sr, int blk, double toneHz, float amp, double decayTau,
                   int onsetBlk, int totalBlks, Mo9Trace* tr)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    PL_MidiOutEvent evs[PL_INSTANCE_MAX_OUT_EVENTS];
    float inBuf[1024], outBuf[1024];
    double phase = 0.0;
    int pos;
    int prevP = -1;
    const int onsetSmp = onsetBlk * blk;
    const int totalSmp = totalBlks * blk;

    mo9_reset(tr);
    init_param_block(&pb);
    pb.value[PL_PARAM_ENGINE_MOTOR] = (float)motor;
    pb.value[PL_PARAM_FFT_SIZE] = (float)fftIdx;
    pb.value[PL_PARAM_PITCH_SOURCE] = (float)src;
    pb.value[PL_PARAM_PITCH_REFERENCE] = (float)ref;
    pb.value[PL_PARAM_PITCH_DETECTOR] = (float)det;
    pb.value[PL_PARAM_DETECTION_PROFILE] = (float)prof;
    pb.value[PL_PARAM_PITCH_MIN_HZ] = minHz;
    pb.value[PL_PARAM_MIDI_OUT_MODE] = (float)midiMode;
    pb.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
    pb.value[PL_PARAM_MPE_OUT_BEND_RANGE] = 48.0f;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 8.0f;

    inst = pl_instance_create();
    if (inst == NULL) return 0;
    pl_instance_prepare(inst, sr, blk, 1, 1, &pb);
    pl_instance_service(inst);
    pl_instance_service(inst);
    tr->latency = pl_instance_latency(inst);

    /* Consume the prepare-time panic block so the measured loop starts at a
     * clean local block 0. In local coordinates the first MPE handshake is
     * emitted at sample 0 and therefore arrives at exactly the configured
     * PL_MidiDelay value. */
    {
        const float* inP[1] = {inBuf};
        float* outP[1] = {outBuf};
        int nEv = 0;
        memset(inBuf, 0, sizeof(inBuf));
        pb.generation++;
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, (const float* const*)inP, outP, 1, 1, blk, NULL, 0, evs,
                            PL_INSTANCE_MAX_OUT_EVENTS, &nEv);
    }

    pos = 0;
    while (pos + blk <= totalSmp) {
        int i, nEv = 0, k;
        const float* inP[1] = {inBuf};
        float* outP[1] = {outBuf};
        memset(inBuf, 0, sizeof(inBuf));
        if (pos >= onsetSmp) {
            const double inc = 2.0 * MO_PI * toneHz / sr;
            for (i = 0; i < blk; ++i) {
                const double tSec = (double)(pos + i - onsetSmp) / sr;
                const double env = (decayTau > 0.0) ? exp(-tSec / decayTau) : 1.0;
                inBuf[i] = (float)(amp * env * sin(phase + inc * (double)i));
            }
            phase = fmod(phase + inc * (double)blk, 2.0 * MO_PI);
        }
        pb.generation++;
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, (const float* const*)inP, outP, 1, 1, blk, NULL, 0, evs,
                            PL_INSTANCE_MAX_OUT_EVENTS, &nEv);
        for (k = 0; k < nEv; ++k) {
            const long long tAbs = (long long)pos + evs[k].sampleOffset;
            const PL_MidiEvent* e = &evs[k].event;
            if (tr->handshakeAbs < 0 && e->type == PL_MIDI_CC && e->channel == 1 && e->note == 6 &&
                e->velocity == 15) {
                tr->handshakeAbs = tAbs;
            }
            if (tr->firstNoteOnAbs < 0 && e->type == PL_MIDI_NOTE_ON && e->velocity > 0 &&
                e->channel >= 1 && e->channel <= 16) {
                tr->firstNoteOnAbs = tAbs;
                tr->firstNoteOnVel = e->velocity;
                tr->firstNoteOnCh = e->channel;
            }
            if (tr->firstNoteOnCh >= 0 && e->channel == tr->firstNoteOnCh &&
                e->type == PL_MIDI_CHANNEL_PRESSURE && tAbs >= tr->firstNoteOnAbs) {
                const int p = e->velocity;
                if (p < 0 || p > 127) tr->pressureOutOfRange = 1;
                if (tr->firstPressure < 0) tr->firstPressure = p;
                prevP = p;
                tr->lastPressure = p;
                ++tr->pressureCount;
            }
        }
        pos += blk;
    }
    (void)prevP;
    pl_instance_destroy(&inst);
    return 1;
}

static void test_mo9a_psola_zero_delay(void)
{
    Mo9Trace tr;
    const double detMs =
        (double)pl_pitch_detect_nominal_sync_ms(1 /* YIN Fast */, 1 /* Bass */, 60.0f);
    const int detSmp = (int)floor(detMs * 0.001 * (double)MO_SR + 0.5);
    const long long onset = 20LL * MO_BLK;
    const int ok = mo9_run(1 /* PSOLA */, 2 /* 4096 */, PL_SRC_FREE, PL_REF_SNAP_TO_NOTE,
                           1 /* YIN Fast */, 1 /* Bass */, 60.0f, PL_MIDI_OUT_MODE_VOICES_MPE,
                           (double)MO_SR, MO_BLK, 110.0, 0.5f, 0.0, 20, 120, &tr);
    const int expectedDelay = (tr.latency > detSmp) ? (tr.latency - detSmp) : 0;
    const long long tOnRel = (tr.firstNoteOnAbs >= 0) ? (tr.firstNoteOnAbs - onset) : -1;

    printf("\n[MO9a] PSOLA + YIN Fast Bass + Free + Voices (MPE): 0-sample MIDI delay\n");
    {
        char detail[224];
        snprintf(detail, sizeof(detail),
                 "L=%d smp (%.2f ms) Ddet=%d smp (%.1f ms) delay=%lld noteOn=+%.2f ms", tr.latency,
                 1000.0 * (double)tr.latency / (double)MO_SR, detSmp, detMs, tr.handshakeAbs,
                 tOnRel >= 0 ? 1000.0 * (double)tOnRel / (double)MO_SR : -1.0);
        check(ok && tr.latency > 0 && 1000.0 * (double)tr.latency / (double)MO_SR > 10.0 &&
                  1000.0 * (double)tr.latency / (double)MO_SR < 25.0 && expectedDelay == 0 &&
                  tr.handshakeAbs == 0,
              "MO9a1 PSOLA 18 ms -> 0-sample MIDI delay", detail);
        check(tOnRel >= 0 && tOnRel < (long long)detSmp,
              "MO9a2 Note-On before nominal detector sync (no +15 ms confirm)", detail);
    }
}

static void test_mo9b_vocoder_alignment(void)
{
    Mo9Trace tr;
    const double detMs =
        (double)pl_pitch_detect_nominal_sync_ms(1 /* YIN Fast */, 0 /* Vocal */, 60.0f);
    const int detSmp = (int)floor(detMs * 0.001 * (double)MO_SR + 0.5);
    const long long onset = 20LL * MO_BLK;
    const int ok = mo9_run(0 /* Phase Vocoder */, 2 /* 4096 */, PL_SRC_FREE, PL_REF_SNAP_TO_NOTE,
                           1 /* YIN Fast */, 0 /* Vocal */, 60.0f, PL_MIDI_OUT_MODE_VOICES_MPE,
                           (double)MO_SR, MO_BLK, 110.0, 0.5f, 0.0, 20, 150, &tr);
    const int expectedDelay = (tr.latency > detSmp) ? (tr.latency - detSmp) : 0;
    const long long tOnRel = (tr.firstNoteOnAbs >= 0) ? (tr.firstNoteOnAbs - onset) : -1;

    printf("\n[MO9b] Phase Vocoder 4096 + YIN Fast Vocal + Free: L_audio - D_det alignment\n");
    {
        char detail[224];
        snprintf(detail, sizeof(detail),
                 "L=%d (%.2f ms) Ddet=%d (%.1f ms) delay=%lld expected=%d noteOn=+%.2f ms",
                 tr.latency, 1000.0 * (double)tr.latency / (double)MO_SR, detSmp, detMs,
                 tr.handshakeAbs, expectedDelay,
                 tOnRel >= 0 ? 1000.0 * (double)tOnRel / (double)MO_SR : -1.0);
        check(ok && tr.latency > detSmp && expectedDelay > 0 &&
                  tr.handshakeAbs == (long long)expectedDelay,
              "MO9b1 Vocoder delay = L_audio - D_det", detail);
        check(tOnRel >= 0 && tOnRel >= (long long)(tr.latency - detSmp - MO_BLK) &&
                  tOnRel <= (long long)(tr.latency + MO_BLK),
              "MO9b2 Note-On lands near Vocoder audio latency (~88 ms)", detail);
    }
}

static void test_mo9c_fixed_root_full_delay(void)
{
    Mo9Trace tr;
    const int ok = mo9_run(0 /* Phase Vocoder */, 2 /* 4096 */, PL_SRC_MIDI_POLY, PL_REF_FIXED_A4,
                           1 /* YIN Fast */, 0 /* Vocal */, 60.0f, PL_MIDI_OUT_MODE_VOICES_MPE,
                           (double)MO_SR, MO_BLK, 110.0, 0.5f, 0.0, 20, 30, &tr);

    printf("\n[MO9c] MIDI Poly + Fixed Root + Phase Vocoder: full L_audio delay\n");
    {
        char detail[192];
        snprintf(detail, sizeof(detail), "L=%d smp (%.2f ms) delay=%lld smp", tr.latency,
                 1000.0 * (double)tr.latency / (double)MO_SR, tr.handshakeAbs);
        check(ok && tr.latency > 0 && 1000.0 * (double)tr.latency / (double)MO_SR > 80.0 &&
                  1000.0 * (double)tr.latency / (double)MO_SR < 95.0 &&
                  tr.handshakeAbs == (long long)tr.latency,
              "MO9c Fixed Root keeps full audio delay (L_audio)", detail);
    }
}

static void test_mo9d_fast_attack(void)
{
    Mo9Trace tr;
    const int ok =
        mo9_run(1 /* PSOLA */, 2 /* 4096 */, PL_SRC_FREE, PL_REF_SNAP_TO_NOTE, 1 /* YIN Fast */,
                1 /* Bass */, 60.0f, PL_MIDI_OUT_MODE_VOICES_MPE, (double)MO_SR, MO_BLK, 110.0,
                0.7071f /* -6 dBFS RMS */, 0.25, 20, 160, &tr);

    printf("\n[MO9d] Fast-Attack Envelope: crisp Velocity/Channel Pressure\n");
    {
        char detail[192];
        snprintf(detail, sizeof(detail), "vel=%d p0=%d pLast=%d pCount=%d outOfRange=%d",
                 tr.firstNoteOnVel, tr.firstPressure, tr.lastPressure, tr.pressureCount,
                 tr.pressureOutOfRange);
        check(ok && tr.firstNoteOnVel >= 100 && tr.firstPressure >= 100,
              "MO9d1 attack Velocity and initial Channel Pressure >= 100", detail);
        check(tr.pressureCount >= 4 && tr.lastPressure >= 0 && tr.lastPressure < tr.firstPressure &&
                  tr.pressureOutOfRange == 0,
              "MO9d2 pressure decays smoothly, no out-of-range values", detail);
    }
}

/* --- MO10: Native poly-expression 16-voice capability -------------------- */

static void test_mo10_poly_expr_16(void)
{
    PL_MpeOut* m = pl_mpe_out_create();
    PL_MpeFrame f;
    PL_MidiEvent ev[256];
    int v, i, n;
    int noteOns = 0, noteOffs = 0, cc74 = 0, rpn = 0;
    unsigned int onMask = 0u, offMask = 0u;

    printf("\n[MO10a] PL_MpeOut poly_expr_16: 16 voices on Ch 1..16\n");
    check(m != NULL, "MO10 create", "pl_mpe_out_create failed");
    if (m == NULL) return;

    pl_mpe_out_reset(m);
    pl_mpe_out_set_poly_expr_16(m, 1);
    check(pl_mpe_out_get_poly_expr_16(m) == 1, "MO10a0 flag getter", "poly_expr_16 == 1");
    frame_default(&f, PL_MIDI_OUT_MODE_VOICES_MPE, 0);
    f.nVoices = 16;
    for (v = 0; v < 16; ++v)
        voice_set(&f, v, 1, 40 + v, (float)(40 + v), 0.0f);
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 256);
    for (i = 0; i < n; ++i) {
        const PL_MidiEvent* e = &ev[i];
        if (e->type == PL_MIDI_NOTE_ON && e->velocity > 0) {
            ++noteOns;
            if (e->channel >= 1 && e->channel <= 16) onMask |= (1u << e->channel);
        } else if (e->type == PL_MIDI_CC) {
            if (e->note == 74) ++cc74;
            if (e->note == 101 || e->note == 100 || e->note == 6 || e->note == 38) ++rpn;
        }
    }
    {
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "noteOn=%d onMask=0x%X cc74=%d rpn=%d active=%d clipped=%d", noteOns, onMask, cc74,
                 rpn, pl_mpe_out_active_voice_count(m), pl_mpe_out_clipped_voice_count(m));
        check(noteOns == 16 && onMask == 0x1FFFEu && cc74 == 16 && rpn == 0 &&
                  pl_mpe_out_active_voice_count(m) == 16 && pl_mpe_out_clipped_voice_count(m) == 0,
              "MO10a 16 voices on Ch 1..16, no MCM/RPN, 0 clipped", detail);
    }

    for (v = 0; v < 16; ++v)
        f.voice[v].active = 0;
    n = pl_mpe_out_process(m, &f, MO_DT, ev, 256);
    for (i = 0; i < n; ++i) {
        if (ev[i].type == PL_MIDI_NOTE_OFF) {
            ++noteOffs;
            if (ev[i].channel >= 1 && ev[i].channel <= 16) offMask |= (1u << ev[i].channel);
        }
    }
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "noteOff=%d offMask=0x%X active=%d", noteOffs, offMask,
                 pl_mpe_out_active_voice_count(m));
        check(noteOffs == 16 && offMask == 0x1FFFEu && pl_mpe_out_active_voice_count(m) == 0 &&
                  pl_mpe_out_clipped_voice_count(m) == 0,
              "MO10b release all 16 emits 16 Note-Offs incl. Ch 1", detail);
    }
    pl_mpe_out_destroy(&m);
}

static void test_mo10_instance_choir(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float inBuf[MO_BLK], outBuf[MO_BLK];
    PL_MidiOutEvent evs[PL_INSTANCE_MAX_OUT_EVENTS];
    double phase = 0.0;
    int k, pos = 0;
    const int total = (int)(1.8 * (double)MO_SR);
    PL_UiState ui;
    int noteOns[17] = {0};
    int mcmCount = 0;
    unsigned int noteChMask = 0u;

    printf("\n[MO10c] PL_Instance 16-voice Custom Choir (poly-expr 16)\n");
    init_param_block(&pb);
    pb.value[PL_PARAM_ENGINE_MOTOR] = 3.0f;
    pb.value[PL_PARAM_PITCH_SOURCE] = 4.0f;
    pb.value[PL_PARAM_HARMONY_KEY] = 0.0f;
    pb.value[PL_PARAM_HARMONY_SCALE] = 0.0f;
    pb.value[PL_PARAM_HARMONY_VOICING] = 15.0f;
    pb.value[PL_PARAM_HARMONY_TRACK] = 100.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 16.0f;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
    pb.value[PL_PARAM_MIDI_OUT_MODE] = 2.0f;
    pb.value[PL_PARAM_MPE_OUT_BEND_RANGE] = 48.0f;
    for (k = 0; k < 16; ++k)
        pb.value[pl_params_harmony_slot_id(k)] = (float)(1 + (k % 5));

    inst = pl_instance_create();
    if (inst == NULL) {
        check(0, "MO10c create", "pl_instance_create failed");
        return;
    }
    pl_instance_set_midi_out_poly_expr_16(inst, 1);
    pl_instance_prepare(inst, (double)MO_SR, MO_BLK, 1, 1, &pb);
    pl_instance_service(inst);
    pl_instance_service(inst);

    pl_rt_guard_reset();
    pl_rt_guard_enter("mo10 instance");
    while (pos + MO_BLK <= total) {
        int nEv, i;
        fill_sine(inBuf, MO_BLK, 440.0, 0.30f, &phase);
        nEv = run_instance_block(inst, &pb, inBuf, outBuf, MO_BLK, evs, PL_INSTANCE_MAX_OUT_EVENTS);
        for (i = 0; i < nEv; ++i) {
            const PL_MidiEvent* e = &evs[i].event;
            if (e->type == PL_MIDI_NOTE_ON && e->velocity > 0) {
                if (e->channel >= 1 && e->channel <= 16) {
                    ++noteOns[e->channel];
                    noteChMask |= (1u << e->channel);
                }
            } else if (e->type == PL_MIDI_CC) {
                if (e->channel == 1 && e->note == 6 && e->velocity == 15) ++mcmCount;
            }
        }
        pos += MO_BLK;
    }
    pl_rt_guard_exit();
    pl_instance_get_ui(inst, &ui);
    {
        char detail[192];
        int totalOn = 0;
        for (k = 1; k <= 16; ++k)
            totalOn += noteOns[k];
        snprintf(detail, sizeof(detail),
                 "active=%d clipped=%d mask=0x%X totalOn=%d mcm=%d rtViol=%d drops=%d",
                 ui.midiOutActiveVoices, ui.midiOutClippedVoices, noteChMask, totalOn, mcmCount,
                 pl_rt_guard_violation_count(), instance_dropped_total(inst));
        check(ui.midiOutActiveVoices == 16 && ui.midiOutClippedVoices == 0 &&
                  noteChMask == 0x1FFFEu && totalOn >= 16 && mcmCount == 0 &&
                  pl_rt_guard_violation_count() == 0 && pl_rt_guard_lock_count() == 0 &&
                  !instance_dropped_total(inst),
              "MO10c 16 voices active on Ch 1..16, 0 clipped, no MCM, RT-safe", detail);
    }
    pl_instance_destroy(&inst);
}

/* --- main ----------------------------------------------------------------- */

int main(void)
{
    printf("PitchLab WP-87a MPE-Out tests (MO1..MO10)\n");

    test_mo1();
    test_mo2();
    test_mo3();
    test_mo4();
    test_mo5();
    test_mo6();

    printf("\n[MO7] PL_Instance Harmony/Freeze Integration\n");
    test_mo7_satb();
    test_mo7_custom_choir(64);
    test_mo7_custom_choir(256);
    test_mo7_custom_choir(1024);
    test_mo7_fixed_stack();
    test_mo7_freeze();

    test_mo8_sweep_free();
    test_mo8_sweep_harmony();
    test_mo8_onset_retrigger();
    test_mo8_bend_rail();
    test_mo8_pressure();
    test_mo8_cold_start();

    test_mo9a_psola_zero_delay();
    test_mo9b_vocoder_alignment();
    test_mo9c_fixed_root_full_delay();
    test_mo9d_fast_attack();

    test_mo10_poly_expr_16();
    test_mo10_instance_choir();

    printf("\nSUMMARY: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
