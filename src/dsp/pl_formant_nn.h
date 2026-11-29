/*
 * PitchLab - WP-75: Neuronales Formant-Mapping (Inferenz, reines C11)
 *
 * Rechnet ein kleines MLP (65 -> 64 -> 128 -> 64 tanh -> 64) auf den
 * Reflexionskoeffizienten. Die Gewichte liegen als const-Arrays im generierten
 * pl_formant_weights.h (erzeugt von ml/src/pitchlab_ml/export_weights.py),
 * nicht als Datei: kein Parsing, keine Allokation, kein Datei-IO im Audio-Pfad.
 *
 * Einordnung: Das Netz sagt die *Differenz* der normierten Koeffizienten
 * voraus. Es verschiebt damit den Vokaltrakt so, wie er sich beim Singen mit
 * veraenderter Tonhoehe tatsaechlich mitbewegt (gelernt aus VocalSet).
 *
 * Sicherheit:
 *   - Eingang sind k1..k64 einer Ordnung-64-Analyse, exakt wie im
 *     Trainingsdatensatz (tools/pl_dataset_gen.c nutzt dieselbe
 *     pl_lpc_shared-Analyse).
 *   - Ausgang wird auf |k| <= PL_FNN_K_MAX geklemmt. Das Netz ist ungebunden;
 *     ohne Klemmung koennten Pole auf den Einheitskreis wandern und der
 *     IIR-Filter wuerde instabil.
 *   - Die Zielwerte werden zeitlich geglaettet (Ein-Pol-Tiefpass). Die Mischung
 *     zweier Werte aus (-1,1) bleibt in (-1,1); die Stabilitaet ist damit auch
 *     waehrend Uebergaengen garantiert.
 *   - Alles ist deterministisch und ohne Zustand ausserhalb von PL_FormantNN.
 *
 * Nur aktiv, wenn PL_ENABLE_FORMANT_NN gesetzt ist (Default AUS); sonst wird
 * diese Datei gar nicht gebaut und der Kern bleibt bit-identisch.
 */

#ifndef PL_FORMANT_NN_H_INCLUDED
#define PL_FORMANT_NN_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Anzahl der vom Modell verarbeiteten Koeffizienten (k1..k64). WP-75: seit dem
 * Lag-Window-Wegfall liefert die Analyse scharfe Formanten ueber alle
 * Ordnungen; das Netz sieht und ersetzt deshalb den vollen Vektor. */
#define PL_FNN_K_COUNT  ( 64 )

/* Harte Obergrenze der Ziel-k. Der Filteraufbau (step-up-Rekursion) ist fuer
 * |k| < 1 stabil; 0,999 ist dieselbe Notbremse wie in lpc_levinson(). */
#define PL_FNN_K_MAX    ( 0.999 )

/* Glaettzeitkonstante der Ziel-k in Millisekunden. 20 ms entspricht dem
 * Uebergang, den die Formant-Stufe (formantMix) ebenfalls verwendet: kurz
 * genug fuer Vokalwechsel, lang genug gegen Zittern. */
#define PL_FNN_SMOOTH_MS ( 20.0 )

typedef struct PL_FormantNN {
    float  smoothK[PL_FNN_K_COUNT];  /* geglaettete Ziel-k                   */
    double sampleRate;
    double tauMs;
    int    primed;                   /* 0 = erster Aufruf setzt direkt       */
    int    modelIndex;               /* Index in PL_FNN_MODELS               */
} PL_FormantNN;

/* Anzahl der einkompilierten Formant-Modelle (>= 1). */
int pl_formant_nn_model_count(void);
/* Anzeigename des Modells `index` oder NULL ausserhalb [0 .. count-1]. */
const char* pl_formant_nn_model_name(int index);
/* Modellwechsel nur per Zeiger (Control-Thread). Klemmt den Index; die
 * Glaettung (smoothK) bleibt erhalten, damit ein Wechsel klickfrei ist. */
void pl_formant_nn_set_model(PL_FormantNN* nn, int modelIndex);

/* Konfiguration (Control-Thread). Setzt den Zustand zurueck. */
void pl_formant_nn_init(PL_FormantNN* nn, double sampleRate, double tauMs);

/* Zustand loeschen (z. B. bei Seek/Reset). Danach setzt der naechste Aufruf
 * die Ziel-k ohne Einschwingen. */
void pl_formant_nn_reset(PL_FormantNN* nn);

/*
 * Vorwaertspassage. Audio-Thread, allokationsfrei, deterministisch.
 *
 *   k       64 Reflexionskoeffizienten (k_1..k_64 der Ordnung-64-Analyse)
 *   factor  Pitch-Faktor > 0 (1.0 = unveraendert); wird als log2 uebergeben
 *   nSamples  Samples seit dem letzten Aufruf (fuer die zeitbasierte Glaettung)
 *   out     64 Ziel-k, bereits geklemmt und geglaettet
 *
 * Bei ungueltigem `factor` (< = 0, NaN) wird 1.0 angenommen; bei nicht
 * endlichen Eingaben wird der betroffene Koeffizient als 0 behandelt.
 */
void pl_formant_nn_predict(PL_FormantNN* nn, const float* k, float factor,
                           int nSamples, float* out);

#ifdef __cplusplus
}
#endif

#endif /* PL_FORMANT_NN_H_INCLUDED */
