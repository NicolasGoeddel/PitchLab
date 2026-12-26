/*
 * PitchLab - Multi-Voice MIDI-Out & MPE-Out (WP-87a).
 *
 * Pure C11, zero allocations/locks/logging in the audio path. Emits either
 * standard polyphonic MIDI (all 16 voices on Channel 1) or spec-compliant MPE
 * Lower Zone output (Channel 1 master, Channels 2..16 member channels).
 *
 * Default mode 0 (Pitch Detect) is NOT handled here; the legacy monophonic
 * PL_MidiOut path stays 100 % untouched.
 */
#ifndef PL_MPE_OUT_H_INCLUDED
#define PL_MPE_OUT_H_INCLUDED

#include "pl_midi_out.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PL_MPE_MAX_VOICES (16)
#define PL_MPE_LOWER_MASTER_CH (1)
#define PL_MPE_LOWER_FIRST_CH (2)
#define PL_MPE_LOWER_LAST_CH (16)
#define PL_MPE_LOWER_MAX_VOICES (15) /* Channels 2..16 */

typedef enum
{
    PL_MIDI_OUT_MODE_PITCH_DETECT = 0, /* Legacy mono pitch detection (Ch 1) */
    PL_MIDI_OUT_MODE_VOICES_MIDI = 1, /* All 16 active voices, standard MIDI (Ch 1) */
    PL_MIDI_OUT_MODE_VOICES_MPE = 2 /* MPE Lower Zone: Ch 1 Master, Ch 2..16 (15 voices) */
} PL_MidiOutMode;

typedef struct
{
    int active; /* 1 = voice is ACTIVE in pool (0 = IDLE/PRIMING/RELEASING) */
    int targetNote; /* discrete MIDI note 0..127 (Scale/Chord/MIDI), or -1 if
                     * pitch-derived (Free/Sidechain/Fixed Stack) */
    float continuousMidi; /* sounding fractional MIDI pitch (e.g. 60.23f), or -1.0f */
    float formantPct; /* per-voice formant offset in % (-50..+50, 0 = neutral) */
    float gainScale; /* per-voice dynamics gain (e.g. humGain, 1.0 = neutral) */
} PL_MpeVoiceSnap;

typedef struct
{
    int enabled; /* 1 = MIDI Out enabled */
    int mode; /* PL_MIDI_OUT_MODE_VOICES_MIDI or _VOICES_MPE */
    int audioGated; /* 1 = gate on voiced + levelGate (150 ms hangover);
                     * 0 = follow voice[].active directly (Fixed Root MIDI) */
    int voiced; /* input voiced && confidence >= gate (1 when Freeze frozen) */
    int onset; /* 1 = genuine detector onset this block (0 while Freeze frozen) */
    float rms; /* input RMS (linear) for velocity curve + level gate */
    int nVoices; /* number of valid entries in voice[] (0..PL_MPE_MAX_VOICES) */
    PL_MpeVoiceSnap voice[PL_MPE_MAX_VOICES];
} PL_MpeFrame;

typedef struct PL_MpeOut PL_MpeOut;

PL_MpeOut* pl_mpe_out_create(void);
void pl_mpe_out_destroy(PL_MpeOut** mpe);
void pl_mpe_out_reset(PL_MpeOut* mpe);

/* Thread-safe atomic parameter mirrors (same conventions as pl_midi_out). */
void pl_mpe_out_set_bend_range(PL_MpeOut* mpe, int semitones); /* 1..96, def 48 */
void pl_mpe_out_set_velocity_floor_db(PL_MpeOut* mpe, float db); /* -90..-12, def -48 */
void pl_mpe_out_set_velocity_ceiling_db(PL_MpeOut* mpe, float db); /* -30..0, def -6 */

/* Native polyphonic-expression host mode (e.g. CLAP_NOTE_DIALECT_CLAP):
 *   0 = standard MIDI MPE Lower Zone (Ch 1 master, Ch 2..16 = max 15 voices,
 *       emits MCM + RPN 0 handshake, clips voice 16). [Default]
 *   1 = host translates channels 1..16 into note_id-based native expressions
 *       (all 16 voices on channels 1..16, no MCM/RPN handshake, 0 clipping). */
void pl_mpe_out_set_poly_expr_16(PL_MpeOut* mpe, int enable);
int pl_mpe_out_get_poly_expr_16(const PL_MpeOut* mpe);

/* Process one audio block (dtSec = nSamples / sampleRate). Writes up to
 * maxOut events to `out` and returns the event count. Allocation-free. */
int pl_mpe_out_process(PL_MpeOut* mpe, const PL_MpeFrame* frame, float dtSec, PL_MidiEvent* out,
                       int maxOut);

/* Cleanly release all active notes and (if MPE zone was active) tear down the
 * Lower Zone (MCM CC6=0). Used when switching back to Pitch Detect or
 * disabling MIDI Out. Allocation-free. */
int pl_mpe_out_deactivate(PL_MpeOut* mpe, PL_MidiEvent* out, int maxOut);

/* Panic: emit All-Notes-Off + All-Sound-Off + Pitch-Bend-Center on every
 * channel used by the current mode (Ch 1 in Voices MIDI; Ch 1..16 in MPE)
 * and reset internal state. Allocation-free. */
int pl_mpe_out_panic(PL_MpeOut* mpe, PL_MidiEvent* out, int maxOut);

/* Live UI telemetry (relaxed atomic loads, safe from any thread). */
int pl_mpe_out_active_voice_count(const PL_MpeOut* mpe); /* 0..16 */
int pl_mpe_out_clipped_voice_count(const PL_MpeOut* mpe); /* 0..1 (0 in poly-expr 16) */

#ifdef __cplusplus
}
#endif

#endif /* PL_MPE_OUT_H_INCLUDED */
