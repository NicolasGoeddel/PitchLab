/*
 * PitchLab - WSOLA-Motor (Paket D): Waveform-Similarity Overlap-Add + Resampling
 *
 * ZWECK
 *   Echtzeitfaehiger WSOLA-Kern (Choice 3 = PL_VOICE_MOTOR_WSOLA) als
 *   pitch-detektorunabhaengige Zeitbereichs-Alternative zu PSOLA.
 *
 * VERFAHREN
 *   1. 4.-Ordnung Butterworth-Anti-Aliasing-Tiefpass bei Up-Pitching
 *      (factor > 1.02); bei factor <= 1.02 vollstaendig gebypasst (transparent).
 *   2. WSOLA Time-Scale Modification (TSM) mit 20-ms-Hann-Fenster (50 % COLA,
 *      w[i] + w[i + H_s] == 1.0 exakt) und zweistufiger Coarse-to-Fine
 *      Normalized Cross-Correlation (NCC) ueber +-16.5 ms (33 ms Spannweite ->
 *      sauber bis 5-Saiter-Bass B0 = 30.87 Hz und polyphone Akkorde).
 *   3. Feste, driftfreie Zeitbasis: Soll-Analyseposition direkt aus
 *      (inWritePos - 1 - latency) + (tsmWritePos - tsmReadPos) / factor
 *      abgeleitet -> 0 Samples Drift auch ueber Stunden.
 *   4. 4-Punkt-Catmull-Rom (Cubic Hermite) Resampler auf dem TSM-Ring.
 *
 * Reines C11, keine Host-Abhaengigkeit. Allokation nur in create()/prepare().
 */

#ifndef PL_WSOLA_H_INCLUDED
#define PL_WSOLA_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Faktor-Grenzen (-2 .. +4 Oktaven). */
#define PL_WSOLA_MIN_FACTOR ( 0.125f )
#define PL_WSOLA_MAX_FACTOR ( 16.0f )

typedef struct PL_WsolaVoice PL_WsolaVoice;

/* Nominal-Latenz in Samples: H_s + W_search (~26.5 ms @ 48 kHz = 1272 Samples).
 * Zusammen mit PL_POLY_FRAME_SIZE (128) ergibt das 1400 Samples (29.2 ms). */
int pl_wsola_nominal_latency(double sampleRate);

/* WP-111: Effective audio group delay of WSOLA as a function of pitch factor.
 * At factor <= 1.02 returns pl_wsola_nominal_latency(sampleRate) unchanged.
 * For up-pitch (1.02..2.0+), WSOLA's NCC template tracks the causal boundary
 * (inWritePos - 2*H), shifting actual delay smoothly down to ~836 samples
 * @ 48 kHz (17.4 ms vs 26.5 ms nominal). Pure math, audio-thread safe. */
int pl_wsola_effective_delay(double sampleRate, double factor);

/* Erzeugt eine Streaming-Voice. nChannels 1..2, maxBlock > 0. */
PL_WsolaVoice* pl_wsola_voice_create(int nChannels, double sampleRate,
                                     int maxBlock);
void pl_wsola_voice_destroy(PL_WsolaVoice** v);

/* Konfiguration/Reset (Control-Thread). */
void pl_wsola_voice_prepare(PL_WsolaVoice* v, double sampleRate,
                            int nChannels, int maxBlock);
void pl_wsola_voice_reset(PL_WsolaVoice* v);

/* Nominal-Latenz in Samples. */
int  pl_wsola_voice_latency(const PL_WsolaVoice* v);

/* Ziel-Faktor (0.25..16.0); intern im log2-Raum per glideMs geglaettet. */
void  pl_wsola_voice_set_factor(PL_WsolaVoice* v, float factor);
void  pl_wsola_voice_set_glide_ms(PL_WsolaVoice* v, float ms);
void  pl_wsola_voice_reset_factor(PL_WsolaVoice* v, float factor);
float pl_wsola_voice_smoothed_factor(const PL_WsolaVoice* v);

/* WP-112: Returns 1 if voice `v` and unison leader `ref` have drifted out of
 * WSOLA TSM phase (> 0.5 samples read-phase offset or different grain start)
 * while sharing the same buffer geometry. Read-only, O(1), audio-thread safe. */
int pl_wsola_voice_phase_differs(const PL_WsolaVoice* v,
                                 const PL_WsolaVoice* ref);

/* WP-112: Copies WSOLA TSM phase & AA state from unison leader `ref` into `v`
 * (called at the end of a raised-cosine crossfade when output == leader ->
 * 0-step, click-free re-lock). All buffers preallocated; zero allocs. */
void pl_wsola_voice_copy_phase_from(PL_WsolaVoice* v,
                                    const PL_WsolaVoice* ref);

/* Blockverarbeitung (Audio-Thread, allokations-/lock-/logfrei). */
void pl_wsola_voice_process(PL_WsolaVoice* v,
                            const float* const* in, float* const* out,
                            int nChannels, int nSamples);

/* Wie pl_wsola_voice_process, nutzt fuer die NCC-Aehnlichkeitssuche jedoch
 * ein latenzgleiches Referenzsignal `refMono` (z. B. unweissgefiltertes
 * Eingangssignal fuer den LPC-Residuums-Pfad). Bei refMono == NULL identisch
 * zu pl_wsola_voice_process. */
void pl_wsola_voice_process_with_ref(PL_WsolaVoice* v,
                                     const float* const* in,
                                     const float* refMono,
                                     float* const* out,
                                     int nChannels, int nSamples);

#ifdef __cplusplus
}
#endif

#endif /* PL_WSOLA_H_INCLUDED */
