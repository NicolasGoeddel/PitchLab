/*
 * PitchLab - Poly-Engine (Meilenstein P6, Polyphonie/Harmonisierung)
 *
 * Ebene ueber dem Voice-Pool: gemeinsamer 128-Sample-FIFO/Hop, Note->Faktor,
 * Gain-Management (voiceMix) und deterministische Dekorrelation. Die
 * Dry/Wet-Mischung inkl. Dry-Ring, Wet-Gate und Peak-Limiter liegt seit
 * WP-26/S5b in einer internen PL_Mix-Instanz; das Wet-Gate wird aus dem
 * Notenzustand des Voice-Pools abgeleitet (offen, solange eine Note klingt /
 * gehalten wird). Der Dry-Anteil wird nie gemutet.
 *
 * Reines C, ohne JUCE/SAF. Keine Allokation/Locks/Logs im Audio-Pfad.
 */

#ifndef PL_POLY_ENGINE_H_INCLUDED
#define PL_POLY_ENGINE_H_INCLUDED

#include "pl_voice_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Mischmodi (Parameter voiceMix). */
typedef enum {
    PL_MIX_SUM_1_OVER_N      = 0, /* kohaerent-additiv, pegelneutral (Default) */
    PL_MIX_SUM_1_OVER_SQRT_N = 1, /* 1/sqrt(N), lauter */
    PL_MIX_AUTO_AGC          = 2  /* langsamer AGC (300 ms) auf Eingangs-RMS */
} PL_VoiceMix;

/* pitchReference (identisch zu pl_factor_resolver / Choice-Indizes).
 * Im Poly-Betrieb gibt es keinen per-Stimme-Audioreferenzpfad; FOLLOW_REFERENCE
 * deckt der eigene Quellmodus REFERENCE ab (kein per-Stimme-Audiopfad). */
#define PL_POLY_REF_SNAP_TO_NOTE ( 0 )
#define PL_POLY_REF_FOLLOW_INPUT ( 1 )
#define PL_POLY_REF_FIXED_A4     ( 2 )

typedef struct PL_PolyEngine PL_PolyEngine;

PL_PolyEngine* pl_poly_engine_create(void);
void           pl_poly_engine_destroy(PL_PolyEngine** eng);

/* (Re-)Konfiguration ausschliesslich im Nicht-Audio-Thread (Allokation). */
void pl_poly_engine_prepare(PL_PolyEngine* eng, double sampleRate,
                            int nChannels, int maxBlock);
void pl_poly_engine_reset(PL_PolyEngine* eng);

/* FFT-Groesse/Oversampling der Stimmen-Engines (Nicht-Audio-Thread, wirksam
 * beim naechsten prepare). Default PL_POLY_FFT_SIZE/PL_POLY_OSAMP. */
void pl_poly_engine_set_fft_size(PL_PolyEngine* eng, int fftSize, int osamp);

void  pl_poly_engine_set_max_voices(PL_PolyEngine* eng, int maxVoices);
void  pl_poly_engine_set_mix_mode(PL_PolyEngine* eng, int mode);
void  pl_poly_engine_set_dry_wet(PL_PolyEngine* eng, float wet01);
void  pl_poly_engine_set_spread(PL_PolyEngine* eng, float spread01);
void  pl_poly_engine_set_reference(PL_PolyEngine* eng, int refMode);
void  pl_poly_engine_set_a4(PL_PolyEngine* eng, float a4Hz);
/* Referenz-Note des Fixed-Modus (MIDI-Note 0..127, Default 69 = A4). Wirkt
 * nur im Modus PL_POLY_REF_FIXED_A4: (440/a4)*2^((note-ref)/12). */
void  pl_poly_engine_set_fixed_reference_note(PL_PolyEngine* eng, int note);
void  pl_poly_engine_set_detected_f0(PL_PolyEngine* eng, float f0, int voiced);
void  pl_poly_engine_set_glide_ms(PL_PolyEngine* eng, float ms);

/* Experimentelle Betriebsart (WP-45): Identity Phase Locking aller
 * Stimmen-Engines dieses Verbunds. modi 0 = Aus, 1 = Voll, 2 = Schmal,
 * 3 = Traege, 4 = Gebiet. Wird gespiegelt und in prepare() auf die
 * vorallokierten Stimmen angewendet. Nur Control-Thread
 * (service()/prepare). */
void  pl_poly_engine_set_phase_lock_mode(PL_PolyEngine* eng, int mode);

/* Experimentelle Betriebsart der Formant-Stufe (WP-60) aller Stimmen-Engines
 * dieses Verbunds: 0 = Ignore, 1 = Preserve, 2 = Remove. Wird gespiegelt und
 * in prepare() auf die vorallokierten Stimmen angewendet. Nur Control-Thread. */
void  pl_poly_engine_set_formant_mode(PL_PolyEngine* eng, int mode);

/* Globaler Halbton-Offset (Parameter pitchSemitones). Addiert sich auf alle
 * klingenden Noten; intern wird 2^(semitones/12) gebildet und auf 0.25..4.0
 * begrenzt. */
void  pl_poly_engine_set_pitch_offset_semitones(PL_PolyEngine* eng, float semitones);

/* Gemeldete Latenz in Samples aus der zentralen Quelle pl_latency_samples()
 * (PL_LATENCY_FRAME + konfigurierte FFT, osamp- und kanalunabhaengig). */
int   pl_poly_engine_get_latency(const PL_PolyEngine* eng);

/* Note-Events (sample-genau: Aufruf zwischen zwei process()-Segmenten).
 * pl_poly_engine_note_on liefert die belegte Stimme (>=0) oder -1; der
 * Rueckgabewert erlaubt dem Swap-Layer, den Noten-Spiegel zu pflegen. */
int   pl_poly_engine_note_on(PL_PolyEngine* eng, int note, int velocity);
void  pl_poly_engine_note_off(PL_PolyEngine* eng, int note);
void  pl_poly_engine_all_notes_off(PL_PolyEngine* eng);

/* Setzt die Faktoren ALLER klingenden Noten sofort auf das aktuelle Ziel
 * (Snap, keine Glide). Wird fuer den schnellen Pitch-Bend
 * benutzt: der Bend-Offset ist bereits im PL_Bend (~10 ms) geglaettet, der Snap
 * verhindert eine zusaetzliche 80-ms-Engine-Glide. Der Note-/Offset-Glide
 * bleibt fuer Aenderungen ohne aktiven Bend erhalten. */
void  pl_poly_engine_snap_factors(PL_PolyEngine* eng);

/* Verarbeitet ein Segment. in/out: nCh x nSamples (FLAT, kanalweise). */
void  pl_poly_engine_process(PL_PolyEngine* eng,
                             const float* const* in,
                             float* const* out,
                             int nCh, int nSamples);

/* UI/Diagnose (nur atomare/plain Reads). */
int   pl_poly_engine_active_voices(const PL_PolyEngine* eng);
int   pl_poly_engine_voice_note(const PL_PolyEngine* eng, int v);
int   pl_poly_engine_voice_state(const PL_PolyEngine* eng, int v);
float pl_poly_engine_voice_gain(const PL_PolyEngine* eng, int v);
/* Pan-Gain einer Stimme auf Kanal ch (0..1); Nachweis pro-Stimme-Panning. */
float pl_poly_engine_voice_pan(const PL_PolyEngine* eng, int v, int ch);
/* Aktuell geglaetteter Pitch-Faktor einer Stimme (Diagnose/Glide-Nachweis). */
float pl_poly_engine_voice_smoothed_factor(const PL_PolyEngine* eng, int v);
float pl_poly_engine_last_wet_rms(const PL_PolyEngine* eng);

/* Allokationsfreie, atomare Stimmen-Laufzaehler (Diagnose/Tests).
 *   voicesProcessed  : Stimme x Block, die tatsaechlich verarbeitet wurde.
 *   voicesSkippedIdle: Stimme x Block, die als reine IDLE-Stimme uebersprungen
 *                      wurde (kein Tick/Gain/Pan/FFT-Frame).
 *   voicePrimeBlocks : Bloecke, in denen mindestens eine Stimme primte.
 *   voiceFrames      : Anzahl tatsaechlich gerechneter FFT-Frames (apply). */
typedef struct {
    unsigned long long voicesProcessed;
    unsigned long long voicesSkippedIdle;
    unsigned long long voicePrimeBlocks;
    unsigned long long voiceFrames;
} PL_PolyVoiceCounters;

void pl_poly_engine_get_counters(const PL_PolyEngine* eng,
                                 PL_PolyVoiceCounters* out);

#ifdef __cplusplus
}
#endif

#endif /* PL_POLY_ENGINE_H_INCLUDED */
