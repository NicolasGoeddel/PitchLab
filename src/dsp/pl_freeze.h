/*
 * PitchLab - audio freeze / seamless vocal loop engine (WP-114).
 *
 * Pure C11, host-neutral. Real-time safe: all buffers are allocated once in
 * pl_freeze_prepare(); capture uses an O(1) double-buffer pointer swap and the
 * audio path never allocates, locks, logs or copies whole buffers.
 */
#ifndef PL_FREEZE_H_INCLUDED
#define PL_FREEZE_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

#define PL_FREEZE_MAX_SEC             ( 8.0 )
#define PL_FREEZE_TONE_MS             ( 250.0f )  /* default vowel capture window */
#define PL_FREEZE_TONE_LOOKBACK_MS    ( 350.0f )  /* fallback lookback if tail dipped */
#define PL_FREEZE_MIN_PHRASE_MS       ( 100.0f )  /* minimum hold-rec duration */
#define PL_FREEZE_ENGAGE_XFADE_MS     ( 15.0f )   /* click-free Live <-> Frozen blend */
#define PL_FREEZE_MIN_XFADE_MS        ( 5.0f )
#define PL_FREEZE_MAX_XFADE_MS        ( 250.0f )
#define PL_FREEZE_AUTO_TARGET_RMS     ( 0.12589254f ) /* -18 dBFS */
#define PL_FREEZE_AUTO_NOISE_FLOOR    ( 0.002f )      /* -54 dBFS: do not boost silence */
#define PL_FREEZE_AUTO_GAIN_MIN       ( 0.25f )       /* -12 dB */
#define PL_FREEZE_AUTO_GAIN_MAX       ( 8.0f )        /* +18 dB */
#define PL_FREEZE_AUTO_PEAK_CEIL      ( 0.89125f )    /* -1 dBFS safety cap */
#define PL_FREEZE_RMS_BLOCK           ( 128 )

typedef enum {
    PL_FREEZE_MODE_TONE_PINGPONG = 0, /* smooth forward/backward vowel pad */
    PL_FREEZE_MODE_TONE_PHASE    = 1, /* forward phase-aligned vowel loop */
    PL_FREEZE_MODE_PHRASE_REC    = 2, /* hold-to-record seamless phrase loop */
    PL_FREEZE_MODE_PHRASE_RETRO  = 3, /* retrospective seamless phrase loop */
    PL_FREEZE_MODE_COUNT         = 4
} PL_FreezeMode;

typedef enum {
    PL_FREEZE_STATE_LIVE      = 0,
    PL_FREEZE_STATE_RECORDING = 1,
    PL_FREEZE_STATE_FROZEN    = 2
} PL_FreezeState;

typedef struct PL_Freeze PL_Freeze;

/* Control-Thread (allocation only here). */
PL_Freeze* pl_freeze_create(void);
void       pl_freeze_destroy(PL_Freeze** f);
int        pl_freeze_prepare(PL_Freeze* f, double sampleRate);
void       pl_freeze_reset(PL_Freeze* f);

/* Configuration (Audio-Thread or Control-Thread, allocation-/lock-free). */
void pl_freeze_set_mode(PL_Freeze* f, int mode);
void pl_freeze_set_phrase_sec(PL_Freeze* f, float sec);   /* 0.5..8.0 s */
void pl_freeze_set_xfade_ms(PL_Freeze* f, float ms);      /* 5..250 ms */
void pl_freeze_set_auto_level(PL_Freeze* f, int enabled); /* 0/1 */

/* Transport / Capture triggers (Audio-Thread, allocation-/lock-free). */
void pl_freeze_capture_retro(PL_Freeze* f);
void pl_freeze_record_start(PL_Freeze* f);
void pl_freeze_record_stop(PL_Freeze* f);
void pl_freeze_unfreeze(PL_Freeze* f);

/* Process one mono block. Returns 1 if the freeze output is actively
 * contributing (FROZEN or fading out to LIVE), 0 when strictly LIVE
 * (wetOut[i] == liveIn[i] bit-identically). */
int pl_freeze_process(PL_Freeze* f, const float* liveIn, float* wetOut,
                      int nSamples);

/* Diagnostics / Telemetry. */
int   pl_freeze_get_state(const PL_Freeze* f);
float pl_freeze_get_loop_sec(const PL_Freeze* f);
float pl_freeze_get_play_pos01(const PL_Freeze* f);
float pl_freeze_get_norm_gain(const PL_Freeze* f);

#ifdef __cplusplus
}
#endif

#endif /* PL_FREEZE_H_INCLUDED */
