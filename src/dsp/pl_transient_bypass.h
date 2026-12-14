/*
 * PitchLab - Unvoiced-/Transienten-Bypass (Paket D)
 *
 * ZWECK
 *   Gemeinsame, latenzausgerichtete Erkennung und 1:1-Ueberblendung von
 *   stimmlosen Konsonanten/Zischlauten (s, f, sh, h) sowie harten Plosiv-/
 *   Pick-/Slap-Transienten (t, k, p, Bass-Slap) fuer alle fuenf Motoren
 *   (Phase Vocoder, PSOLA, Pitch-Sync FFT, WSOLA und Multi-Res FFT).
 *
 *   Laeuft EINMAL pro 128-Sample-Hop in PL_PolyEngine auf inFIFO[0]. Durch den
 *   gemeinsamen Verzoegerungsring (motorDelaySamples) und 2 ms Lookahead
 *   steht die weiche 4-ms-Blende genau am Konsonanten-/Transienten-Einsatz
 *   auf 1.0, waehrend gestimmte Vokale/Toene/Akkorde 100 % gepitcht bleiben.
 *
 * Reines C11, keine Host-Abhaengigkeit. Allokation nur in create()/prepare().
 */

#ifndef PL_TRANSIENT_BYPASS_H_INCLUDED
#define PL_TRANSIENT_BYPASS_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PL_TransientBypass PL_TransientBypass;

PL_TransientBypass* pl_transient_bypass_create(double sampleRate, int maxBlock);
void pl_transient_bypass_destroy(PL_TransientBypass** tb);

void pl_transient_bypass_prepare(PL_TransientBypass* tb, double sampleRate,
                                 int maxBlock);
void pl_transient_bypass_reset(PL_TransientBypass* tb);

void pl_transient_bypass_set_enabled(PL_TransientBypass* tb, int enabled);
int  pl_transient_bypass_get_enabled(const PL_TransientBypass* tb);

/* Verarbeitet einen 128-Sample-Frame (nSamples <= maxBlock).
 * Schreibt das um `motorDelaySamples` verzoegerte Rohsignal nach `rawOut` und
 * die geglaettete Bypass-Huellkurve [0..1] nach `envOut`.
 * Rueckgabe: 1 wenn aktiviert und mind. ein Sample envOut > 1e-5f, sonst 0. */
int pl_transient_bypass_push(PL_TransientBypass* tb,
                             const float* in, int nSamples,
                             int detVoiced, int motorDelaySamples,
                             float* rawOut, float* envOut);

#ifdef __cplusplus
}
#endif

#endif /* PL_TRANSIENT_BYPASS_H_INCLUDED */
