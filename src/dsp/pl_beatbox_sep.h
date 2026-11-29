/*
 * PitchLab - Paket G: Echtzeit-Beatbox-/Gesangs-Separator (reines C11)
 *
 * ZWECK
 *   Trennt einen Mono-Audiostrom kausal und in Echtzeit in einen harmonischen
 *   Anteil (`harmOut`, fuer Pitch-Shifter + LPC-Formanten) und einen
 *   perkussiven/Beatbox-Anteil (`percOut`, fuer latenzausgerichtete
 *   0-dB-Durchleitung).
 *
 *   Beide Ausgaenge summieren sich nach der Anlaufzeit (`pl_beatbox_sep_nominal_latency`)
 *   exakt wieder zum verzoegerten Eingangssignal (`harm + perc == input`,
 *   Rekonstruktionsfehler < -110 dBFS).
 *
 * BACKENDS
 *   - Bei PL_ENABLE_FORMANT_NN == 1 (`make buildnn` / `make testnn`):
 *     kausales 2-Schicht-GRU-Netz (~34k Parameter) auf 40 perzeptuellen Baendern
 *     (40 Log-Betraege + 40 kausale Frame-Deltas).
 *   - Bei PL_ENABLE_FORMANT_NN == 0 (`make` / `make test`):
 *     leichtgewichtiger reiner C11-DSP-Fallback mit identischer API und Latenz.
 *
 * SCHICHT- & ECHTZEITREGELN
 *   Reines C11, keine JUCE-/Host-Includes. Alle Puffer werden ausschliesslich
 *   in `pl_beatbox_sep_create()` vorallokiert; `pl_beatbox_sep_process()` ist
 *   allokations-, lock- und logfrei.
 */

#ifndef PL_BEATBOX_SEP_H_INCLUDED
#define PL_BEATBOX_SEP_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PL_BeatboxSep PL_BeatboxSep;

/* Nominale algorithmische Latenz in Samples:
 *   1024 @ <= 50 kHz (21.3 ms @ 48 kHz),
 *   2048 @ >  50 kHz (21.3 ms @ 96 kHz). */
int pl_beatbox_sep_nominal_latency(double sampleRate);

/* Paket H: Betriebsart. 0 = Aus (inaktiv), 1 = Nativ (reiner C11-DSP-Fallback),
 * 2..1+M = NN-Modell (Index = mode - 2) aus PL_BBNN_MODELS. In einem NN=0-Build
 * faellt mode >= 2 sauber auf "Nativ" zurueck. Ein Wechsel der Betriebsart
 * tauscht nur Zeiger/Index; Latenz bleibt identisch, kein Neuaufbau noetig. */
int  pl_beatbox_sep_model_count(void);
const char* pl_beatbox_sep_model_name(int index);
void pl_beatbox_sep_set_mode(PL_BeatboxSep* s, int mode);
int  pl_beatbox_sep_get_mode(const PL_BeatboxSep* s);

/* Erzeugt einen vorallokierten Separator fuer `sampleRate` und `hopSize`
 * (Default 128). Rueckgabe NULL bei Fehler / Speichermangel. */
PL_BeatboxSep* pl_beatbox_sep_create(double sampleRate, int hopSize);

/* Gibt den Separator frei und setzt `*s = NULL`. */
void pl_beatbox_sep_destroy(PL_BeatboxSep** s);

/* Setzt alle FIFO-/OLA-/GRU-/Huellkurven-Zustaende auf Stille zurueck. */
void pl_beatbox_sep_reset(PL_BeatboxSep* s);

/* Verarbeitet `nSamples` Mono-Eingang und schreibt die getrennten Anteile nach
 * `harmOut` und `percOut` (duerfen nicht NULL sein, duerfen nicht mit
 * `inMono` aliasen wenn beide getrennt benoetigt werden).
 * Audio-Thread: keine Allokation, kein Lock, kein Log. */
void pl_beatbox_sep_process(PL_BeatboxSep* s, const float* inMono,
                            float* harmOut, float* percOut, int nSamples);

/* Gibt 1 zurueck, wenn das GRU-NN-Backend einkompiliert und aktiv ist, sonst 0. */
int pl_beatbox_sep_uses_nn(void);

#ifdef __cplusplus
}
#endif

#endif /* PL_BEATBOX_SEP_H_INCLUDED */
