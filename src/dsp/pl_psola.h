/*
 * PitchLab - PSOLA-Motor (WP-48a/48b): Streaming-Voice mit Grain-Scheduler
 *
 * ZWECK
 *   Echtzeitfaehiger PSOLA-Kern als Baustein fuer einen waehlbaren Motor
 *   (WP-48). Dieses Modul ist die STREAMING-Voice: es verarbeitet Bloecke wie
 *   eine Stimme der Poly-Engine, haelt Ein-/Ausgabepuffer vor und allokiert im
 *   Audio-Pfad nicht. Seit WP-48b ist die Voice als experimenteller Motor im
 *   Poly-Pfad waehlbar (pl_voice_pool_set_motor / pl_poly_swap_set_motor /
 *   pl_instance_set_motor); die Latenz folgt dem aktiven Motor. Es gibt
 *   weiterhin keinen Parameter und keinen State-Einfluss.
 *
 * VERFAHREN
 *   PSOLA (Pitch Synchronous Overlap and Add): Koerner von zwei Perioden
 *   Laenge, Hann-Fenster, 50 % Ueberlappung, Resampling auf die Zielperiode.
 *   Der Scheduler haelt den Abstand zwischen Schreib- und Analysezeiger
 *   begrenzt: Bei Aufwaerts-Shift wird ein Korn wiederholt, bei Abwaerts-Shift
 *   eines uebersprungen. Dadurch bleibt die Ausgabe im Gleichschritt mit der
 *   Eingabe, ohne dass der Puffer "in die Zukunft" laufen muss.
 *
 *   - Voiced: Periodenmarke kommt von aussen (YIN/CMNDF im Aufrufer), pro Block.
 *   - Unvoiced (Periode 0): Der Faktor laeuft weich auf 1 zurueck, ausgegeben
 *     wird das latenzrichtige Rohsignal (siehe WP-48c).
 *   - Latenz: konfigurierbarer Synthese-Offset (Default 2 Perioden bei 130 Hz,
 *     also 15,4 ms bei 48 kHz). Fuer tiefe Toene wartet der Scheduler auf
 *     genug Eingabe; die gemeldete Latenz ist der Nominalwert.
 *
 * WP-48c - HOERBARKEIT (nach Nutzertest)
 *   - Faktor 1: Es gibt nichts zu verschieben, also wird das Rohsignal
 *     ausgegeben (Rohsignal und Korn-Synthese sind beide auf dieselbe Latenz
 *     bezogen). Ergebnis: Bei Pitch 0 ist der Ausgang bis auf Rundung
 *     identisch mit dem Eingang - kein Korn-Knacken, kein Plattenspieler-
 *     Effekt bei Knarrstimme (getestet: S10).
 *   - Ueberblendung Korn <-> Rohsignal in 2 ms (PL_PSOLA_PASS_TAU_MS), damit
 *     kein Pegelwechsel als Naht hoerbar wird (S11).
 *   - Tonanfang: Der Zielfaktor gilt ab dem ersten Sample; zusaetzlich wirkt
 *     er 100 ms lang auch ohne Voicing, weil die Detektion dort noch nicht
 *     "voiced" meldet. Frueher kamen 30 ms Rohsignal durch - hoerbar als
 *     "das Original kommt kurz durch" (S12).
 *   - Periodenglaettung mit 8 % Totband gegen Zittern (Knarrstimme).
 *
 * GRENZEN (bewusst, siehe ROADMAP WP-48)
 *   - Monophones Material; Akkorde sind mehrdeutig.
 *   - Die Resampling-Variante verschiebt Formanten mit; Formant-Erhalt braucht
 *     die Stufe aus WP-60 oder eine andere Korn-Strategie.
 *   - Transienten: Ein Pegelanstieg setzt fuer 40 ms die Repeat/Skip-Korrektur
 *     aus. Der Anschlag wird dadurch nicht dupliziert (kein Korn zurueck), aber
 *     weiterhin mit dem Zielfaktor gesetzt - er ist also gedehnt, nicht
 *     ent-pitcht. Zeitlich liegt er je nach Kornlage bis zu ~1,25x
 *     Nominal-Latenz spaeter (gemessen 24,8 ms statt 15,4 ms im Burst-Test).
 *   - Unvoiced bleibt ein weiches Zurueckfuehren auf Faktor 1 (getestet ohne
 *     Aussetzer); eine differenzierte Zischlaut-Behandlung ist spaeterer
 *     Feinschliff.
 *
 * Reines C11, keine Host-Abhaengigkeit. Allokation nur in create()/prepare().
 */

#ifndef PL_PSOLA_H_INCLUDED
#define PL_PSOLA_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Unterstuetztes Periodenband (Samples werden intern begrenzt). */
#define PL_PSOLA_MIN_HZ          ( 60.0 )
#define PL_PSOLA_MAX_HZ          ( 1200.0 )

/* Referenzton fuer die Nominal-Latenz (C3). */
#define PL_PSOLA_REF_HZ          ( 130.0 )

/* Faktor-Grenzen wie im Produktivpfad. */
#define PL_PSOLA_MIN_FACTOR      ( 0.25f )
#define PL_PSOLA_MAX_FACTOR      ( 4.0f )

typedef struct PL_PsolaVoice PL_PsolaVoice;

/* Nominal-Latenz (Synthese-Offset) fuer eine Abtastrate, ohne Voice-Instanz.
 * Wird auch vom Poly-Engine-/Swap-Latenzpfad benutzt (PDC). */
int pl_psola_nominal_latency(double sampleRate);

/* Erzeugt eine Streaming-Voice. nChannels 1..2, maxBlock > 0. */
PL_PsolaVoice* pl_psola_voice_create(int nChannels, double sampleRate,
                                     int maxBlock);
void pl_psola_voice_destroy(PL_PsolaVoice** v);

/* Konfiguration/Reset (Control-Thread). Die Puffer werden in create()
 * allokiert; prepare() setzt Zustand und Koeffizienten zurueck. */
void pl_psola_voice_prepare(PL_PsolaVoice* v, double sampleRate,
                            int nChannels, int maxBlock);
void pl_psola_voice_reset(PL_PsolaVoice* v);

/* Nominal-Latenz in Samples (Synthese-Offset). */
int  pl_psola_voice_latency(const PL_PsolaVoice* v);

/* Periodenmarke des aktuellen Blocks (Samples; <= 0 = unvoiced). Der Aufrufer
 * liest sie aus dem vorhandenen Detektor. Audio-Thread, allokationsfrei. */
void pl_psola_voice_set_period(PL_PsolaVoice* v, float periodSamples);

/* Ziel-Faktor (0.25..4.0); intern 1-polig geglaettet. Audio-Thread. */
void pl_psola_voice_set_factor(PL_PsolaVoice* v, float factor);
float pl_psola_voice_smoothed_factor(const PL_PsolaVoice* v);

/* Blockverarbeitung. `in`/`out` haben nChannels Kanaele; nSamples <= maxBlock.
 * Keine Allokation, kein Lock, kein Log. */
void pl_psola_voice_process(PL_PsolaVoice* v,
                            const float* const* in, float* const* out,
                            int nChannels, int nSamples);

#ifdef __cplusplus
}
#endif

#endif /* PL_PSOLA_H_INCLUDED */
