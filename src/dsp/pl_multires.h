/*
 * PitchLab - 2-Band Multi-Resolution FFT Engine (Paket F, Choice 4)
 *
 * ZWECK
 *   Kombiniert zwei phasen- und latenzausgerichtete Phase-Vocoder-Instanzen
 *   (`sparta_pitchShift`) ueber eine nach dem Pitch-Shifting angewandte
 *   Raised-Cosine-Ausgangsspektrum-Maske:
 *     - Tiefband (`longEng`, `N_long` in {1024, 2048, 4096, 8192}): scharfe
 *       Frequenzaufloesung fuer Bass und tiefe Grundtoene (< 800 Hz).
 *     - Hochband (`shortEng`, `N_short = N_long / 4`): 4x kuerzeres Fenster
 *       fuer Transienten, Konsonanten und Oberschwingungen (> 1200 Hz) mit
 *       deutlich reduziertem Pre-Echo.
 *     - Exakte Sample-Ausrichtung: `shortOut` wird um `N_long - N_short`
 *       Samples verzoegert, sodass beide Baender sample-genau (0 Samples
 *       Versatz) summieren.
 *     - Post-Shift-Maskierung verhindert Spektralloecher und Doppelzaehlungen
 *       ueber den gesamten Pitch-Bereich 0.125..16.0 (-3..+4 Oktaven).
 *
 * Reines C11, keine JUCE-/Host-Includes. Allokation nur in create()/prepare().
 */

#ifndef PL_MULTIRES_H_INCLUDED
#define PL_MULTIRES_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

#define PL_MULTIRES_MIN_FACTOR  ( 0.125f )
#define PL_MULTIRES_MAX_FACTOR  ( 16.0f )
#define PL_MULTIRES_CROSS_LO_HZ ( 800.0f )
#define PL_MULTIRES_CROSS_HI_HZ ( 1200.0f )

typedef struct PL_MultiresVoice PL_MultiresVoice;

/* Nominal-Latenz in Samples (= clamp_pow2(fftSize, 1024, 8192)). */
int pl_multires_nominal_latency(int fftSize);

/* Erzeugt eine vorallokierte 2-Band-Voice (nChannels 1..2, maxBlock > 0). */
PL_MultiresVoice* pl_multires_voice_create(int nChannels,
                                           double sampleRate,
                                           int maxBlock,
                                           int fftSize,
                                           int osamp);

void pl_multires_voice_destroy(PL_MultiresVoice** v);

/* Setzt alle internen Puffer und Delay-Ringe allokationsfrei zurueck. */
void pl_multires_voice_reset(PL_MultiresVoice* v);

/* Synchronisierte Parameter fuer beide Baender (Control- / Audio-Thread). */
void  pl_multires_voice_set_factor(PL_MultiresVoice* v, float factor);
void  pl_multires_voice_reset_factor(PL_MultiresVoice* v, float factor);
void  pl_multires_voice_set_glide_ms(PL_MultiresVoice* v, float glideMs);
void  pl_multires_voice_set_phase_lock_mode(PL_MultiresVoice* v, int mode);
float pl_multires_voice_smoothed_factor(const PL_MultiresVoice* v);

/* Blockverarbeitung (Audio-Thread, allokations-/lock-/logfrei). */
void pl_multires_voice_process(PL_MultiresVoice* v,
                               const float* const* in,
                               float* const* out,
                               int nChannels,
                               int nSamples);

#ifdef __cplusplus
}
#endif

#endif /* PL_MULTIRES_H_INCLUDED */
