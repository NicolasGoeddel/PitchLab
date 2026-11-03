/*
 * PitchLab - Poly-Swap (Teil A: FFT-/Oversampling-Anbindung der Poly-Engine)
 *
 * Kapselt ZWEI PL_PolyEngine-Instanzen und tauscht sie bei einer Aenderung von
 * FFT-Groesse/Oversampling klickfrei aus:
 *
 *   Message-Thread : pl_poly_swap_reconfigure() baut die neue Engine
 *                    (ALLE Stimmen) vollstaendig auf, uebernimmt den
 *                    Noten-Zustand und veroeffentlicht sie atomar.
 *   Audio-Thread   : pl_poly_swap_process() erkennt die neue Instanz, fuellt
 *                    sie mit der juengsten Eingangs-Historie vor (kein
 *                    Aussetzer) und blendet alt->neu ueber ~15 ms ueber.
 *   Message-Thread : pl_poly_swap_collect_garbage() gibt die ausgemusterte
 *                    Instanz frei (NIE im Audio-Callback).
 *
 * Garantien:
 *  - Keine Allokation, kein Locking, kein Logging im Audio-Pfad.
 *  - Noten ueberleben den Swap (Neu-Trigger in Stimmen-Reihenfolge ->
 *    gleiche Stimme/Note-Zuordnung, gleiches Panning).
 *  - Latenz wird SOFORT auf die Ziel-Konfiguration gemeldet
 *    (FRAME + FFT, osamp-unabhaengig).
 *
 * Reines C, ohne JUCE/SAF.
 */

#ifndef PL_POLY_SWAP_H_INCLUDED
#define PL_POLY_SWAP_H_INCLUDED

#include "pl_poly_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PL_PolySwap PL_PolySwap;

PL_PolySwap* pl_poly_swap_create(void);
void         pl_poly_swap_destroy(PL_PolySwap** s);

/* Initiale Konfiguration + Vorallokation der Puffer und der aktiven Engine.
 * Ausschliesslich im Nachrichten-Thread aufrufen (Allokation). */
void pl_poly_swap_prepare(PL_PolySwap* s, double sampleRate, int nChannels,
                          int maxBlock, int fftSize, int osamp, int maxVoices);
void pl_poly_swap_reset(PL_PolySwap* s);

/* Aktiviert/deaktiviert den Poly-Pfad. Nur wenn aktiv, wird bei einer
 * Rekonfiguration wirklich eine neue Engine gebaut (spart Speicher/CPU in den
 * anderen Modi). Beim Einschalten wird sofort auf die Ziel-Konfiguration
 * gebracht, falls sie von der aktiven abweicht. */
void pl_poly_swap_set_enabled(PL_PolySwap* s, int enabled);

/* Parameter (Spiegel fuer den Aufbau neuer Engines + Delegation an die aktive
 * bzw. wartende Instanz). */
void pl_poly_swap_set_max_voices(PL_PolySwap* s, int maxVoices);
void pl_poly_swap_set_mix_mode(PL_PolySwap* s, int mode);
void pl_poly_swap_set_dry_wet(PL_PolySwap* s, float wet01);
void pl_poly_swap_set_spread(PL_PolySwap* s, float spread01);
void pl_poly_swap_set_reference(PL_PolySwap* s, int refMode);
void pl_poly_swap_set_a4(PL_PolySwap* s, float a4Hz);
/* Fixed-Modus: Referenz-Note (0..127, Default 69 = A4). */
void pl_poly_swap_set_fixed_reference_note(PL_PolySwap* s, int note);
void pl_poly_swap_set_detected_f0(PL_PolySwap* s, float f0, int voiced);
void pl_poly_swap_set_glide_ms(PL_PolySwap* s, float ms);
void pl_poly_swap_set_pitch_offset_semitones(PL_PolySwap* s, float semitones);
void pl_poly_swap_set_carrier_level_db(PL_PolySwap* s, float db);

/* Note-Events (Audio-Thread, sample-genau). Pflegen zusaetzlich den
 * Noten-Spiegel fuer den Erhalt ueber einen Swap hinweg. */
void pl_poly_swap_note_on(PL_PolySwap* s, int note, int velocity);
void pl_poly_swap_note_off(PL_PolySwap* s, int note);
void pl_poly_swap_all_notes_off(PL_PolySwap* s);

/* Setzt die Faktoren aller klingenden Stimmen sofort auf das aktuelle Ziel
 * (Snap). Wird fuer den schnellen Pitch-Bend genutzt (siehe
 * pl_poly_engine_snap_factors). */
void pl_poly_swap_snap_factors(PL_PolySwap* s);

/* Gemeldete Latenz = FRAME + Ziel-FFT (osamp-unabhaengig). Wird bereits beim
 * Rekonfigurations-Wunsch auf den Zielwert gesetzt. */
int  pl_poly_swap_get_latency(const PL_PolySwap* s);
/* Aktive (bereits getauschte) FFT-Groesse, fuer Diagnose/Test. */
int  pl_poly_swap_active_fft(const PL_PolySwap* s);
int  pl_poly_swap_is_fading(const PL_PolySwap* s);

/* Audio-Thread: Verarbeitung mit Crossfade beim anstehenden Swap. */
void pl_poly_swap_process(PL_PolySwap* s, const float* const* in,
                          float* const* out, int nCh, int nSamples);

/* Message-Thread: Re-Init anfordern. Baut die neue Engine sofort, wenn kein
 * Fade/Retire laeuft, sonst wird die Anfrage aufgeschoben (collect_garbage
 * fuehrt sie aus, sobald frei). Setzt die gemeldete Latenz sofort. */
void pl_poly_swap_reconfigure(PL_PolySwap* s, int fftSize, int osamp);

/* Message-Thread (regelmaessig, z. B. Timer): ausgemusterte Instanz freigeben
 * und aufgeschobene Rekonfiguration ausfuehren. */
void pl_poly_swap_collect_garbage(PL_PolySwap* s);

/* UI/Diagnose (nur lesend). */
int   pl_poly_swap_active_voices(const PL_PolySwap* s);
int   pl_poly_swap_voice_note(const PL_PolySwap* s, int v);
int   pl_poly_swap_voice_state(const PL_PolySwap* s, int v);
float pl_poly_swap_last_wet_rms(const PL_PolySwap* s);

#ifdef __cplusplus
}
#endif

#endif /* PL_POLY_SWAP_H_INCLUDED */
