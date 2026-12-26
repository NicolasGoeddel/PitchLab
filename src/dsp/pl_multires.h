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

#define PL_MULTIRES_MIN_FACTOR     ( 0.125f )
#define PL_MULTIRES_MAX_FACTOR     ( 16.0f )
#define PL_MULTIRES_CROSS_LO_HZ    ( 800.0f )
#define PL_MULTIRES_CROSS_HI_HZ    ( 1200.0f )
#define PL_MULTIRES_MIN_SPLIT_HZ   ( 400.0f )
#define PL_MULTIRES_MAX_SPLIT_HZ   ( 4000.0f )
#define PL_MULTIRES_DEFAULT_SPLIT_HZ ( 1400.0f )

/* Auswahlmodi fuer die kurze Hochband-FFT (Spiegel zu Param multiResShortFft). */
typedef enum {
    PL_MULTIRES_SHORT_AUTO = 0,
    PL_MULTIRES_SHORT_512  = 1,
    PL_MULTIRES_SHORT_1024 = 2,
    PL_MULTIRES_SHORT_2048 = 3,
    PL_MULTIRES_SHORT_MAX  = 3
} PL_MultiresShortChoice;

typedef struct PL_MultiresVoice PL_MultiresVoice;

/* Nominal-Latenz in Samples (= clamp_pow2(fftSize, 1024, 16384)). */
int pl_multires_nominal_latency(int fftSize);

/* Reine C11-Helfer (Paket F.1c): bestimmen effektive Short-FFT (immer < fftLong)
 * und empfohlene Split-Frequenz in Abhaengigkeit von der Samplerate. */
int   pl_multires_resolve_short_fft(int fftLong, int shortChoice, double sampleRate);
float pl_multires_recommended_split_hz(double sampleRate);

/* Erzeugt eine vorallokierte 2-Band-Voice (nChannels 1..2, maxBlock > 0)
 * mit Samplerate-bewussten Defaults (Auto-Short-FFT, empfohlener Split). */
PL_MultiresVoice* pl_multires_voice_create(int nChannels,
                                           double sampleRate,
                                           int maxBlock,
                                           int fftSize,
                                           int osamp);

/* Erweiterte Variante mit expliziter Short-FFT-Wahl und Split-Frequenz. */
PL_MultiresVoice* pl_multires_voice_create_ex(int nChannels,
                                              double sampleRate,
                                              int maxBlock,
                                              int fftSize,
                                              int osamp,
                                              int shortChoice,
                                              float splitHz);

void pl_multires_voice_destroy(PL_MultiresVoice** v);

/* Setzt alle internen Puffer und Delay-Ringe allokationsfrei zurueck. */
void pl_multires_voice_reset(PL_MultiresVoice* v);

/* WP-85: Verteilt die STFT-Hop-Phase beider Baender ueber mehrere Stimmen.
 *
 * `slotIndex` ist der Stimmen-Slot (0..7 werden bit-reversed auf 0,4,2,6,1,5,
 * 3,7 abgebildet), `nSlots` wird fuer die Aufruf-Symmetrie uebergeben und
 * aendert das feste 8er-Raster nicht. Slot 0 behaelt Offset 0 in beiden
 * Baendern (bit-identisch zum Einzelstimmen-Pfad). Die Latenz jedes Bandes
 * bleibt exakt `fftLong` bzw. `fftShort` Samples; `shortDelay` bleibt damit
 * unveraendert. Nur vom Control-Thread (prepare) aufrufen. */
void  pl_multires_voice_set_hop_stagger(PL_MultiresVoice* v,
                                        int slotIndex, int nSlots);
void  pl_multires_voice_set_factor(PL_MultiresVoice* v, float factor);
void  pl_multires_voice_reset_factor(PL_MultiresVoice* v, float factor);
void  pl_multires_voice_set_glide_ms(PL_MultiresVoice* v, float glideMs);
void  pl_multires_voice_set_phase_lock_mode(PL_MultiresVoice* v, int mode);
/* Live-Anpassung der Uebergangsfrequenz (400..4000 Hz) im Audio-Pfad, kein Alloc. */
void  pl_multires_voice_set_split_hz(PL_MultiresVoice* v, float splitHz);
int   pl_multires_voice_fft_short(const PL_MultiresVoice* v);
float pl_multires_voice_split_hz(const PL_MultiresVoice* v);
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
