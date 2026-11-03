/*
 * PitchLab - Carrier-Level als reine Pegel-Hilfe (Regressions-Fix R1).
 *
 * Der Parameter `carrierLevel` skaliert im Poly-Pfad ausschliesslich Stimme 0
 * (Carrier) innerhalb der Poly-Engine. In den Mono-Pfaden (FREE / MIDI_MONO)
 * gibt es keinen separaten Carrier - dort IST der Ausgang der Carrier. Damit
 * der Regler in allen drei Modi wirkt, wird dort dieselbe lineare Kennlinie als
 * Ausgangsverstaerkung angewandt.
 *
 * Reines C, ohne Allokation/Locking/Logging; im Sample-Pfad unbedenklich.
 */

#ifndef PL_CARRIER_GAIN_H_INCLUDED
#define PL_CARRIER_GAIN_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Untere Grenze: -60 dB gilt als stumm (-inf). Obere Grenze +12 dB. */
#define PL_CARRIER_LEVEL_MIN_DB ( -60.0f )
#define PL_CARRIER_LEVEL_MAX_DB (  12.0f )

/* dB -> linearer Faktor. db <= -60 -> 0.0 (stumm), 0 dB -> 1.0, +12 dB ->
 * ~3.981. Keine Division, keine NaN-/Inf-Erzeugung. */
float pl_carrier_gain_db_to_linear(float db);

/* Multipliziert n Samples je Kanal mit `gain`. Bei gain == 1.0 wird nichts
 * geschrieben (bit-identisch zum unveraenderten Pfad, A/B-Gate). */
void pl_apply_carrier_gain(float* const* out, int nCh, int n, float gain);

#ifdef __cplusplus
}
#endif

#endif /* PL_CARRIER_GAIN_H_INCLUDED */
