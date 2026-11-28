/*
 * PitchLab - Pitch-synchrone FFT-Engine (dritter Motor)
 *
 * ZWECK
 *   Echtzeitfaehige, pitch-synchrone Phase-Vocoder-Voice als dritter
 *   waehlbarer Motor neben Phase Vocoder (0) und PSOLA (1). Sie verarbeitet
 *   Bloecke wie eine Stimme der Poly-Engine und allokiert im Audio-Pfad nicht.
 *
 * KONSTRUKTION
 *   - Die Analyselaenge folgt der Tonhoehe: L = min(PSYNC_PERIODS * Periode,
 *     Fensterobergrenze). Die Obergrenze kommt aus dem Parameter
 *     `psyncWindowMs` (Millisekunden). Niedrig = kurz/knackig, aber bassschwach;
 *     hoch = bassfest, aber laenger.
 *   - Die FFT-Groesse der einzelnen Frames folgt dem AKTUELLEN Fenster
 *     (kleinste vorallokierte Zweierpotenz >= L). Ein hoher Ton mit kurzem
 *     Fenster und hoher Frame-Rate kostet so pro Frame weniger; die Last
 *     bleibt ueber die Tonhoehe nahezu konstant. Die FFT-Groessen sind in
 *     prepare() vorallokiert (kein Create im Audio-Thread).
 *   - Die gemeldete Latenz ist KONSTANT und leitet sich nur aus der Obergrenze
 *     ab (NfftMax + maxHop), nicht aus der aktuellen Tonhoehe oder der
 *     aktuellen Frame-FFT. Intern kurze Fenster werden durch die feste
 *     Verzoegerung des Ausgabepfads ausgeglichen, damit der Host immer
 *     denselben Wert sieht.
 *   - Periode kommt von aussen (vorhandener Detektor). Unvoiced/unklar: ein
 *     sicheres Standardfenster (Fallback auf eine Referenzperiode) sorgt fuer
 *     defined Verhalten statt NaN/Stillstand.
 *
 * Reines C11, keine Host-Abhaengigkeit. Nutzt ausschliesslich den vorhandenen
 * FFT-Adapter pl_fft.h. Allokation nur in create()/prepare().
 */

#ifndef PL_PSYNC_H_INCLUDED
#define PL_PSYNC_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Perioden im Analysefenster (Ziel vor der Deckelung). */
#define PL_PSYNC_PERIODS            ( 3.0f )

/* Referenzperiode fuer unvoiced/unklar (200 Hz). */
#define PL_PSYNC_FALLBACK_HZ        ( 200.0f )

/* Faktor-Grenzen (-2 .. +4 Oktaven). */
#define PL_PSYNC_MIN_FACTOR         ( 0.125f )
#define PL_PSYNC_MAX_FACTOR         ( 16.0f )

typedef struct PL_Psync PL_Psync;

/* Anzahl Samples der Fensterobergrenze fuer windowMs bei sampleRate.
 * (mind. 64, damit eine sinnvolle FFT existiert) */
int pl_psync_cap_samples(int windowMs, double sampleRate);

/* Gemeldete, KONSTANTE Latenz in Samples fuer eine Fensterobergrenze.
 * Haengt nur von windowMs und der Abtastrate ab, NICHT von der Tonhoehe. */
int pl_psync_nominal_latency(int windowMs, double sampleRate);

/* Erzeugt eine Voice. nChannels 1..2, maxBlock > 0, windowMs > 0. */
PL_Psync* pl_psync_create(int nChannels, double sampleRate, int maxBlock,
                          int windowMs);
void      pl_psync_destroy(PL_Psync** p);

/* (Re-)Konfiguration/Reset (Control-Thread). Allokation nur hier. */
void pl_psync_prepare(PL_Psync* p, double sampleRate, int nChannels,
                      int maxBlock, int windowMs);
void pl_psync_reset(PL_Psync* p);

/* Gemeldete (konstante) Latenz in Samples. */
int  pl_psync_latency(const PL_Psync* p);

/* Periodenmarke des aktuellen Blocks (Samples; <= 0 = unvoiced/unklar).
 * Audio-Thread, allokationsfrei. */
void pl_psync_set_period(PL_Psync* p, float periodSamples);

/* Ziel-Faktor (0.25..4.0). Audio-Thread, allokationsfrei. */
void  pl_psync_set_factor(PL_Psync* p, float factor);
void  pl_psync_set_glide_ms(PL_Psync* p, float ms);
void  pl_psync_reset_factor(PL_Psync* p, float factor);
float pl_psync_smoothed_factor(const PL_Psync* p);

/* Test-/Diagnoseschalter (Default je 1 = klickfrei bzw. Hysterese an).
 * crossfadeEnabled = 0 stellt das fruehere Verhalten wieder her (Phasen-
 * historie beim Groessenwechsel auf null, sofortiger Wechsel) - nur fuer den
 * A/B-Nachweis der Klickmessung. hysteresisEnabled = 0 waehlt die jeweils
 * kleinste passende FFT ohne Asymmetrie - nur fuer den Vibrato-Nachweis.
 * Beide sind keine Host-Parameter und werden nicht gespeichert. */
void pl_psync_set_crossfade_enabled(PL_Psync* p, int enabled);
void pl_psync_set_hysteresis_enabled(PL_Psync* p, int enabled);

/* Blockverarbeitung. `in`/`out` haben nChannels Kanaele; nSamples <= maxBlock.
 * Keine Allokation, kein Lock, kein Log. */
void pl_psync_process(PL_Psync* p,
                      const float* const* in, float* const* out,
                      int nChannels, int nSamples);

/* Introspektion (fuer Tests/Bericht). */
int pl_psync_fft_size(const PL_Psync* p);         /* zuletzt benutzte Frame-FFT */
int pl_psync_window_samples(const PL_Psync* p);   /* zuletzt benutztes L */
int pl_psync_hop_samples(const PL_Psync* p);      /* zuletzt benutzter Hop */

#ifdef __cplusplus
}
#endif

#endif /* PL_PSYNC_H_INCLUDED */
