/*
 * PitchLab - Zentrale Latenzquelle (WP-23, S2)
 *
 * Genau EINE Formel fuer die gemeldete Plugin-Latenz:
 *
 *     L(fftSize) = PL_LATENCY_FRAME + fftSize
 *
 * Die Formel ist unabhaengig von Oversampling und Kanalzahl und gilt fuer
 * ALLE Modi (FREE, MIDI_MONO, MIDI_POLY, REFERENCE).
 *
 * Reines C11, keine Allokation, keine Zustandsvariablen. Alle Aufrufer
 * (Codec, Poly-Engine, Poly-Swap, Host-Adapter) beziehen die gemeldete
 * Latenz ausschliesslich hierueber.
 */

#ifndef PL_LATENCY_H_INCLUDED
#define PL_LATENCY_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Frame-/Hop-Groesse des 128er-Ein-/Ausgangs-FIFO. Dies ist der feste
 * Anteil der Gruppenlaufzeit, den sowohl der Codec-Wrapper als auch der
 * Poly-FIFO vor der eigentlichen FFT einfuegen. */
#define PL_LATENCY_FRAME ( 128 )

/* Gemeldete Latenz in Samples fuer eine konfigurierte FFT-Groesse.
 *
 * Begruendung: Der 128er-Frame-FIFO gibt einen Block erst aus, nachdem er
 * ihn gesammelt hat (+PL_LATENCY_FRAME). Die FFT-Engine selbst hat die
 * Netto-Laufzeit inFifoLatency + stepSize = FFT (volle Fensterlaenge; per
 * Impulsantwort verifiziert). Summe = PL_LATENCY_FRAME + fftSize.
 *
 * Oversampling und Kanalzahl haben KEINEN Einfluss:
 *  - stepSize = FFT/osamp aendert nur die Ausgaberate, nicht die volle
 *    Fensterlaufzeit der Engine.
 *  - Die Latenz ist pro Kanal identisch (kanalunabhaengig).
 *
 * Die Formel gilt fuer alle Modi. Eine negative oder unbekannte FFT wird
 * defensiv als 0-Anteil behandelt (nur der Frame bleibt). */
int pl_latency_samples(int fftSize);

#ifdef __cplusplus
}
#endif

#endif /* PL_LATENCY_H_INCLUDED */
