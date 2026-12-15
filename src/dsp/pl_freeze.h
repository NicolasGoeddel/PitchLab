/*
 * PitchLab - audio freeze / seamless vocal loop engine (WP-114 / WP-114b).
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
#define PL_FREEZE_HOLD_MIN_MS         ( 180.0f )
#define PL_FREEZE_ENGAGE_XFADE_MS     ( 15.0f )
#define PL_FREEZE_XFADE_PCT_MIN       ( 2.0f )
#define PL_FREEZE_XFADE_PCT_MAX       ( 50.0f )
#define PL_FREEZE_XFADE_PCT_DEFAULT   ( 30.0f )
#define PL_FREEZE_WAVE_BINS           ( 128 )
#define PL_FREEZE_AUTO_TARGET_RMS     ( 0.12589254f ) /* -18 dBFS */
#define PL_FREEZE_AUTO_NOISE_FLOOR    ( 0.002f )      /* -54 dBFS: do not boost silence */
#define PL_FREEZE_AUTO_GAIN_MIN       ( 0.25f )       /* -12 dB */
#define PL_FREEZE_AUTO_GAIN_MAX       ( 8.0f )        /* +18 dB */
#define PL_FREEZE_AUTO_PEAK_CEIL      ( 0.89125f )    /* -1 dBFS safety cap */
#define PL_FREEZE_RMS_BLOCK           ( 128 )

typedef enum {
    PL_FREEZE_MODE_SMOOTH_PAD = 0, /* Default: wandering phase-aligned Hann grains */
    PL_FREEZE_MODE_PHASE_LOOP = 1, /* Forward center-aligned seamless loop */
    PL_FREEZE_MODE_PING_PONG  = 2, /* Forward<->reverse center-aligned loop */
    PL_FREEZE_MODE_COUNT      = 3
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
void pl_freeze_set_xfade_pct(PL_Freeze* f, float pct);      /* 2..50 % */
void pl_freeze_set_auto_level(PL_Freeze* f, int enabled);   /* 0/1 */

/* Unified Hold-to-Sample trigger (Audio-Thread, allocation-/lock-free).
 * Press (down != 0) starts sampling; release after >= 180 ms commits the
 * captured loop, release before 180 ms clears a frozen loop or is a no-op
 * while live. Reaching 8.0 s commits automatically. */
void pl_freeze_trigger_edge(PL_Freeze* f, int down);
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
float pl_freeze_get_play_pos2(const PL_Freeze* f);
float pl_freeze_get_norm_gain(const PL_Freeze* f);
float pl_freeze_get_xfade_eff_ms(const PL_Freeze* f);
/* Copies up to PL_FREEZE_WAVE_BINS min/max pairs. Returns the number of
 * copied bins (0 and zero-filled outputs while LIVE). */
int   pl_freeze_get_waveform(const PL_Freeze* f, float* outMin,
                             float* outMax, int maxBins);

#ifdef __cplusplus
}
#endif

#endif /* PL_FREEZE_H_INCLUDED */
