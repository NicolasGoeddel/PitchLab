/*
 * PitchLab - WP-110b: Voice Character (Residual-Timbre-Shaping)
 *
 * Reines C11, keine Host-/GUI-Abhaengigkeit. Das Modul formt das gepitchte
 * LPC-Anregungsresiduum, BEVOR die Vokaltrakt-/Formantstufe es wieder
 * aufpraegt:
 *
 *   - tiefe Stimmen (Bass/Bariton): festerer Glottis-Tilt, weiche asymmetrische
 *     Saettigung (Grit, auf < 2.5 kHz bandbegrenzt) und dezentes
 *     Periodenverdoppeln (Fry/Creak),
 *   - hohe Stimmen (Alt/Sopran): weicherer Tilt und stimmhafter Hauch im
 *     Luftband 2.0..6.5 kHz (gegen Zisch-Aufbau bei vielen Stimmen skaliert),
 *   - mittlere Stimmen: sanfter Uebergang mit deterministischer Slot-Streuung.
 *
 * Die per-Stimme-Zufallskoordinaten (tilt/breath/grit) kommen geglaettet aus
 * pl_humanize (PL_HumanizeChar) und sind dort bereits mit Humanize Amount *
 * Voice Character skaliert. Der Register-Keytracking-Bias bleibt hier.
 *
 * Keine Allokation, kein Lock, kein Log, kein Datei-IO im Audio-Pfad. Alle
 * Puffer/Zustaende liegen in der Struktur; der Aufrufer stellt sie bereit.
 *
 * Bei effAmount01 <= 1.0e-6f ist der Aufruf ein exakter, bit-identischer
 * Bypass (das Residuum wird nicht beruehrt).
 */
#ifndef PL_VOICE_CHAR_H_INCLUDED
#define PL_VOICE_CHAR_H_INCLUDED

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PL_VOICE_CHAR_MAX_VOICES ( 16 )

typedef struct {
    int      slot;
    double   sr;
    double   preAlpha;
    double   tiltK;       /* tan(pi * 800 / sr) */
    float    breathNorm;  /* SR-kompensierte Luftband-Normierung (C3) */
    /* Audit D6: einmal in prepare() vorberechnete Zeitkonstanten (kein
     * expf() pro Block/Stimme mehr im Audio-Pfad). */
    float    rmsCoef;
    float    vAtkCoef;
    float    vRelCoef;
    float    satLpCoef;
    float    bpLpCoef;

    /* 1-pole / 1-zero bilinear glottal tilt shelf (0 dB @ 800 Hz) */
    float    tiltDbCur;
    float    tiltX1;
    float    tiltY1;

    /* Aspiration: per-slot xorshift32 + 2-pole Butterworth HPF @ 2 kHz +
     * 1-pole LPF @ 6.5 kHz (air band) + pre-emphasis */
    uint32_t rng;
    float    hpB0, hpB1, hpB2, hpA1, hpA2;
    float    hpX1, hpX2, hpY1, hpY2;
    float    bpLpState;
    float    hpPreX1;

    /* Envelopes, voiced gate, f0/fry phase, de-/re-emphasis for grit */
    float    rmsSqEnv;
    float    deState;
    float    deRmsSqEnv;
    float    satLpState;
    float    rePreX1;
    float    voicedEnv;
    double   f0Phase;     /* [0..2) for f0/2 sub-period AM and f0 breath AM */

    /* WP-113: 20-Hz DC blocker for post-OLA asymmetric grit on Phase Vocoder */
    float    dcX1;
    float    dcY1;
} PL_VoiceChar;

/* Configure coefficients & deterministic slot seed/phase (Control/prepare). */
void pl_voice_char_prepare(PL_VoiceChar* vc, int slot, double sampleRate);

/* Clear filter/envelope state while keeping sr, slot, and coefficients.
 * Resets PRNG and f0Phase to deterministic slot defaults. Audio-thread safe. */
void pl_voice_char_reset(PL_VoiceChar* vc);

/* Process pitched pre-emphasized LPC residual in-place (Audio-thread, RT-safe).
 *
 * effAmount01    : effective Voice Character strength (humanize01 * char01;
 *                  <= 1e-6f -> immediate exact no-op bypass)
 * targetF0Hz     : voice's target fundamental frequency in Hz
 * voiced         : 1 = voiced vowel/note, 0 = unvoiced consonant/silence
 * nActiveVoices  : active sounding voices (>= 1) for gentle anti-hiss scaling
 * randTiltNorm   : per-voice tilt coordinate in [-1, +1] * effAmount01
 * randBreathAmt  : per-voice air coordinate in [0, +1] * effAmount01
 * randGritAmt    : per-voice grit coordinate in [0, +1] * effAmount01
 */
void pl_voice_char_process(PL_VoiceChar* vc,
                           float* resid,
                           int nSamples,
                           float effAmount01,
                           float targetF0Hz,
                           int voiced,
                           int nActiveVoices,
                           float randTiltNorm,
                           float randBreathAmt,
                           float randGritAmt);

/* Shared single source of truth for air-band breath gain (WP-110 / WP-113).
 * Pure math, no state, audio-thread safe. */
float pl_voice_char_breath_gain(float effAmount01, float targetF0Hz,
                                int nActiveVoices, float randBreathAmt);

/* WP-113: Post-OLA time-domain Bass-Grit (< 2.5 kHz, DC-blocked) and
 * Bass-Fry (f0/2 AM < ~147 Hz) for the Phase Vocoder output (already
 * de-emphasized audio; Tilt & Pre-Formant Air run inside sparta_pitchShift).
 * effAmount01 <= 1e-6f -> immediate exact bit-identical no-op bypass. */
void pl_voice_char_process_post_audio(PL_VoiceChar* vc,
                                      float* audio,
                                      int nSamples,
                                      float effAmount01,
                                      float targetF0Hz,
                                      int voiced,
                                      float randGritAmt);

/* Analytical target glottal tilt in dB (shared truth between DSP and UI
 * Spectrum Analyzer, 0 % audio CPU).
 * effAmount01  : effective Voice Character strength (humanize01 * char01)
 * targetF0Hz   : voice target F0 in Hz (<= 0 -> neutral mid register)
 * randTiltNorm : per-voice tilt coordinate in [-1, +1] * effAmount01
 */
float pl_voice_char_tilt_db(float effAmount01, float targetF0Hz,
                            float randTiltNorm);

/* Exact magnitude response in dB of the 800 Hz 1-pole bilinear tilt filter
 * (0 dB at 800 Hz). Pure UI/analysis math, no state. */
float pl_voice_char_tilt_mag_db(float tiltDb, float freqHz, double sampleRate);

#ifdef __cplusplus
}
#endif

#endif /* PL_VOICE_CHAR_H_INCLUDED */
