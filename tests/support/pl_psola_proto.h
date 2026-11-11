/*
 * PitchLab - PSOLA-Bewertungsprototyp (WP-47, nur Testhilfe)
 *
 * ZWECK
 *   Minimaler, deterministischer PSOLA-Kern fuer die Bewertung "PSOLA gegen
 *   den heutigen Phasen-Vocoder" (schlankes WP-47). KEIN Produktivpfad, keine
 *   Engine-Integration, kein Parameter. Der Prototyp arbeitet offline auf einem
 *   kompletten Mono-Puffer; die Periodenmarken kommen von aussen (im
 *   Bewertungstest aus dem vorhandenen YIN/CMNDF-Detektor).
 *
 * VERFAHREN
 *   Pitch Synchronous Overlap and Add: Koerner werden an Analyse-Marken
 *   geschnitten (eine Periode Abstand), auf die Zielperiode resampled und an
 *   Synthese-Marken ueberlappend addiert. Hann-Fenster, 50 % Ueberlappung,
 *   Normalisierung ueber die summierte Fensterflaeche. Kein FFT im Signalweg.
 *
 *   - Voiced: Analyse-Marke a, Synthese-Marke s = a/factor; Kornlaenge zwei
 *     Perioden; Resampling der Kornachse mit dem Faktor.
 *   - Unvoiced (Periode 0): Durchreichen mit Faktor 1 (letzte gueltige Periode),
 *     damit Zischlaute/Konsonanten nicht verstummen.
 *   - Latenz: Synthese-Offset D = 2 * max(p0, p0/factor) Samples; das ist der
 *     Preis fuer die Korn-Mitte und den Resampling-Lookahead.
 *
 * GRENZEN
 *   Fuer monophones Material gedacht. Bei Akkorden ist die Periodenschaetzung
 *   mehrdeutig; der Prototyp liefert dann ein raues, aber finites Ergebnis.
 *   Das ist die bewusst dokumentierte Grenze (siehe ROADMAP WP-48).
 *
 * Reines C11, keine Host-Abhaengigkeit. Allokation nur in create()/destroy()
 * bzw. in der Testhilfe; der Verarbeitungsaufruf allokiert nicht.
 */

#ifndef PL_PSOLA_PROTO_H_INCLUDED
#define PL_PSOLA_PROTO_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PL_PsolaProto PL_PsolaProto;

/* Erzeugt den Zustand und allokiert die Akkumulationspuffer fuer hoechstens
 * `maxSamples` Ausgangssamples. Rueckgabe NULL bei Allokationsfehler. */
PL_PsolaProto* pl_psola_proto_create(double sampleRate, int maxSamples);

/* Gibt Puffer und Zustand frei, setzt *p auf NULL. */
void pl_psola_proto_destroy(PL_PsolaProto** p);

/* Offline-Pitch-Shift. `periodSamples[k]` ist die Periode in Samples fuer den
 * Eingangsindex k*periodStride; 0 = unvoiced. `factor` ist der Ziel-Faktor
 * (0.25..4.0). `out` muss mindestens `n` Samples fassen.
 * Rueckgabe: verwendeter Synthese-Offset D in Samples (>=0); 0 bei
 * ungueltigen Argumenten oder wenn kein voiced-Frame vorliegt (dann wird der
 * Eingang unveraendert nach out kopiert). */
int pl_psola_proto_process(PL_PsolaProto* p,
                           const float* in, int n,
                           const float* periodSamples, int periodStride,
                           float factor, float* out);

#ifdef __cplusplus
}
#endif

#endif /* PL_PSOLA_PROTO_H_INCLUDED */
