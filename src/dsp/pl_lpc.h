/*
 * PitchLab - WP-61: LPC-Zerlegung in Anregung und Klangkörper (Zeitbereich)
 *
 * Reines C11, keine Host-Abhaengigkeit. Alle Puffer werden in create()/
 * prepare() angelegt; im Audio-Pfad wird nur gerechnet (keine Allokation,
 * keine Sperre, kein Log, kein String-Lookup).
 *
 * ---------------------------------------------------------------------------
 * ZWECK
 * ---------------------------------------------------------------------------
 * PSOLA kann Tonhoehe und Formanten im Zeitbereich nicht unabhaengig
 * einstellen: Setzt man Koerner unveraendert in neuen Abstaenden, loeschen sich
 * benachbarte Koerner aus (Phasenkollision, WP-48d nachgewiesen: Formantpegel
 * 0,0001, Pegel halbiert, Klick 0,714). Deshalb wird das Signal VOR der
 * Tonhoehenbearbeitung in seine beiden Anteile zerlegt:
 *
 *   1. LPC-Analyse je Block: Vorhersagekoeffizienten A(z) beschreiben die
 *      Spektralhuellkurve, also die Formanten (Ordnung 32 bei 48 kHz).
 *   2. Residuum (inverse Filterung, FIR): e[n] = x[n] - sum(a[k]*x[n-k]).
 *      Das Ergebnis ist flach - es enthaelt nur die Grundton-Anregung, keine
 *      Formanten. Darauf arbeitet PSOLA ohne Resonanzkollisionen.
 *   3. Forward-Filter (IIR): y[n] = e'[n] + sum(a[k]*y[n-k]). Damit bekommt
 *      das verschobene Signal seinen urspruenglichen Klangkoerper zurueck -
 *      die Formanten stehen wieder an ihrer alten Frequenz.
 *
 * ---------------------------------------------------------------------------
 * ZEITBEZUG DER KOEFFIZIENTEN (wichtig)
 * ---------------------------------------------------------------------------
 * Die Formanten des ausgegebenen Materials stammen aus der Analysezeit
 * (Ausgabe minus PSOLA-Latenz). Wuerde man beim Forward-Filtern die
 * AKTUELLEN Koeffizienten verwenden, laege der Filter ueber den falschen
 * Vokal (bei schnellen Vokalwechseln hoerbar). Deshalb werden die
 * Koeffizientensaetze mit ihrer Analysezeit in einem kleinen Ring gehalten
 * und beim Forward-Filtern der Satz verwendet, der zur Ausgabezeit passt
 * (pl_lpc_set_delay).
 *
 * ---------------------------------------------------------------------------
 * GRENZEN
 * ---------------------------------------------------------------------------
 * - Ordnung 32 loest Formanten bis etwa 5 kHz; hoehere Zischlaute werden nur
 *   grob erfasst (fuer Sprache ausreichend, fuer Zymbeln nicht).
 * - Der Gewinn des Forward-Filters haengt von der LPC-Verstaerkung ab; bei
 *   Stille wird bewusst NICHT gefiltert (A = Identitaet), sonst rauscht es.
 * - Das Verfahren ist deterministisch: gleicher Eingang -> bit-gleiches
 *   Residuum und bit-gleiche Ausgabe.
 */

#ifndef PL_LPC_H_INCLUDED
#define PL_LPC_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Vorhersageordnung. Bei 48 kHz loest Ordnung 32 die Huelle nur bis etwa
 * 750 Hz Polabstand auf - ein sprachtypischer Formant bei 1 kHz wurde damit
 * nachweislich nicht erfasst (Messung: |1/A| hatte bei 1,1 kHz keine Spitze).
 * Ordnung 64 halbiert den Polabstand (rund 375 Hz). */
#define PL_LPC_ORDER            ( 64 )

/* Analysefenster in Samples (42,7 ms bei 48 kHz): laenger als zwei Perioden
 * der tiefsten Stimme, damit die Autokorrelation den Grundton sicher sieht. */
#define PL_LPC_WIN_SAMPLES      ( 2048 )

/* Koeffizienten werden alle PL_LPC_UPDATE Samples neu geschaetzt. */
#define PL_LPC_UPDATE_SAMPLES   ( 128 )

/* Anzahl gespeicherter Koeffizientensaetze (Zeitbezug, siehe oben). */
#define PL_LPC_HISTORY          ( 32 )

typedef struct PL_Lpc PL_Lpc;

PL_Lpc* pl_lpc_create(int channels, double sampleRate, int maxBlock);
void    pl_lpc_destroy(PL_Lpc** l);

/* Konfiguration (Control-Thread). Setzt Puffer und Filterzustaende zurueck.
 * Rueckgabe 1 = Erfolg, 0 = Allokation fehlgeschlagen. */
int pl_lpc_prepare(PL_Lpc* l, double sampleRate, int channels, int maxBlock);
void pl_lpc_reset(PL_Lpc* l);

/* Zeitversatz in Samples, um den das Forward-Filter den Koeffizientensatz
 * gegenueber der Analyse verzoegert (PSOLA-Latenz). */
void pl_lpc_set_delay(PL_Lpc* l, int delaySamples);

/* 1. Analyse + inverse Filterung: schreibt das Residuum. Audio-Thread. */
void pl_lpc_analyze(PL_Lpc* l, const float* const* in, float* const* residual,
                    int nChannels, int nSamples);

/* 3. Forward-Filterung: Residuum -> Audio mit Klangkoerper. Audio-Thread. */
void pl_lpc_synthesize(PL_Lpc* l, const float* const* residual,
                       float* const* out, int nChannels, int nSamples);

/* Diagnose: letzter Stabilitaets-/Aktivwert (0 = letzte Analyse war still). */
int pl_lpc_last_active(const PL_Lpc* l);

/* Diagnose: aktuelle Praediktor-Koeffizienten a[1..order] kopieren.
 * Rueckgabe = Anzahl kopierter Koeffizienten (maxOrder begrenzt). Nur fuer
 * Tests/Messungen; nicht im Audio-Pfad aufrufen. */
int pl_lpc_debug_coefs(const PL_Lpc* l, double* a, int maxOrder);

#ifdef __cplusplus
}
#endif

#endif /* PL_LPC_H_INCLUDED */
