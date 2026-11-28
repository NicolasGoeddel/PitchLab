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
 * VERFAHREN (WP-48d fester Zeitbezug, WP-48e Glissando)
 *   PSOLA (Pitch Synchronous Overlap and Add): Koerner von zwei Perioden
 *   Laenge, Hann-Fenster, 50 % Ueberlappung, Resampling auf die Zielperiode.
 *
 *   Zu jeder Syntheseposition gehoert GENAU EINE Soll-Analyseposition
 *   (Syntheseposition minus Nominal-Latenz). Die Analyseposition wird
 *   INKREMENTELL gefuehrt: pro Korn um genau eine Periode weiter (phasentreu)
 *   und dann in GANZEN Perioden zur Sollposition gezogen.
 *
 *   WP-48e: Frueher wurde sie aus einem festen Periodenraster mit Anker NEU
 *   BERECHNET, und der Anker wurde bei jeder Periodenaenderung zurueckgesetzt.
 *   Bei einem Glissando (stetig aendernde f0) wanderte dadurch die Rasterlage
 *   dauernd, und die Koerner addierten sich nicht mehr phasengleich - hoerbar
 *   als Rasseln (gemessen 9,4 % Amplitudenschwankung; jetzt 2,0 %,
 *   entspricht 0,17 dB und ist unhörbar).
 *
 *   Das 8-%-Totband der Periodenglaettung BLEIBT: Es ist nicht der
 *   Glissando-Bremser, sondern daempft Detektor-Zittern. Ohne es zitterte die
 *   Kornlaenge mit dem Detektor und verzerrte den Klang (gemessen: der
 *   Formantschwerpunkt wanderte von 1074 auf 1936 Hz).
 *
 *   - Voiced: Periodenmarke kommt von aussen (YIN/CMNDF im Aufrufer), pro Block.
 *   - Unvoiced (Periode 0): Der Faktor laeuft weich auf 1 zurueck, ausgegeben
 *     wird das latenzrichtige Rohsignal (siehe WP-48c).
 *   - Latenz: konfigurierbarer Synthese-Offset (Default 2 Perioden bei 130 Hz,
 *     also 15,4 ms bei 48 kHz). Fuer tiefe Toene wartet der Scheduler auf
 *     genug Eingabe; die gemeldete Latenz ist der Nominalwert.
 *
 * HOERBARKEIT (WP-48c/48d, nach Nutzertest)
 *   - Faktor 1: Es gibt nichts zu verschieben, also wird das Rohsignal
 *     ausgegeben (Rohsignal und Korn-Synthese beziehen sich auf dieselbe
 *     Latenz). Bei Pitch 0 ist der Ausgang bis auf Rundung identisch mit dem
 *     Eingang - kein Korn-Knacken, kein Plattenspieler-Effekt bei Knarrstimme
 *     (getestet: S10).
 *   - Ueberblendung Korn <-> Rohsignal in 2 ms (S11).
 *   - Tonanfang: Der Zielfaktor gilt ab dem ersten Sample und auch ohne
 *     Voicing. Ein Pitch-Shifter verschiebt das ganze Signal; frueher kamen
 *     dort 30 ms Original durch (S12, S3).
 *   - Einblender von 5 ms nach jedem Reset: kein Startklick, wenn die Stimme
 *     waehrend laufenden Materials einsetzt.
 *   - Periodenglaettung mit 8 % Totband gegen Zittern (Knarrstimme).
 *
 * GRENZEN (bewusst, siehe ROADMAP WP-48)
 *   - Monophones Material; Akkorde sind mehrdeutig.
 *   - Die Resampling-Variante verschiebt Formanten mit; Formant-Erhalt braucht
 *     die Stufe aus WP-60/61 oder eine andere Korn-Strategie. Im PSOLA-Pfad
 *     ist sie noch NICHT angeschlossen.
 *   - Die Latenz ist exakt bis auf eine halbe Periode (Rasterlage). Gemessen:
 *     Anschlag bei Faktor 2.0 nach 656 Samples, gemeldet 738.
 *   - Bei sehr tiefen Toenen (ab etwa 100 Hz abwaerts) reicht die Nominal-
 *     Latenz nicht immer, um das Korn vollstaendig zu fuellen. Dann wird die
 *     Analyseposition um ganze Perioden zurueckgelegt, statt den Slot leer zu
 *     lassen (leere Slots waren als Knacken hoerbar, schlimmer je tiefer der
 *     Ton). Die tatsaechliche Latenz waechst in diesem Fall um bis zu eine
 *     Periode (bei 70 Hz bis ~28 ms), ohne Knackser.
 *   - Ohne Periodenmarke (unvoiced) ist die Tonhoehe nur grob; das Material
 *     wird aber bearbeitet und nicht mehr unbearbeitet durchgereicht.
 *
 * Reines C11, keine Host-Abhaengigkeit. Allokation nur in create()/prepare().
 */

#ifndef PL_PSOLA_H_INCLUDED
#define PL_PSOLA_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Unterstuetztes Periodenband (Samples werden intern begrenzt). */
#define PL_PSOLA_MIN_HZ          ( 25.0 )
#define PL_PSOLA_MAX_HZ          ( 1200.0 )

/* Referenzton fuer die Nominal-Latenz (C3). */
#define PL_PSOLA_REF_HZ          ( 130.0 )

/* Faktor-Grenzen (-2 .. +4 Oktaven). */
#define PL_PSOLA_MIN_FACTOR      ( 0.125f )
#define PL_PSOLA_MAX_FACTOR      ( 16.0f )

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
/* Sofortiger Perioden-Snap (ohne 60-ms-Glaettung) bei Attack/Onset. */
void pl_psola_voice_snap_period(PL_PsolaVoice* v, float periodSamples);

/* Ziel-Faktor (0.25..4.0); intern 1-polig geglaettet. Audio-Thread. */
void pl_psola_voice_set_factor(PL_PsolaVoice* v, float factor);
void pl_psola_voice_set_glide_ms(PL_PsolaVoice* v, float ms);
void pl_psola_voice_reset_factor(PL_PsolaVoice* v, float factor);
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
