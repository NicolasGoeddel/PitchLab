/*
 * PitchLab - Poly-Engine (Meilenstein P6, Polyphonie/Harmonisierung)
 *
 * Ebene ueber dem Voice-Pool: gemeinsamer 128-Sample-FIFO/Hop, Note->Faktor,
 * Gain-Management (voiceMix) und deterministische Dekorrelation. Die
 * Dry/Wet-Mischung inkl. Dry-Ring, Wet-Gate und Peak-Limiter liegt seit
 * WP-26/S5b in einer internen PL_Mix-Instanz; das Wet-Gate wird standardmaessig
 * aus dem Notenzustand des Voice-Pools abgeleitet (offen, solange eine Note
 * klingt / gehalten wird). Seit WP-46 Schritt 2 kann ein Gate-Wunsch von
 * aussen diesen Default uebersteuern (neutral / offen / geschlossen). Der
 * Dry-Anteil wird nie gemutet.
 *
 * Reines C, ohne JUCE/SAF. Keine Allokation/Locks/Logs im Audio-Pfad.
 */

#ifndef PL_POLY_ENGINE_H_INCLUDED
#define PL_POLY_ENGINE_H_INCLUDED

#include "pl_voice_pool.h"
#include "pl_humanize.h"
#include "pl_engine_params.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Mischmodi (Parameter voiceMix). */
typedef enum {
    PL_MIX_SUM_1_OVER_N      = 0, /* kohaerent-additiv, pegelneutral (Default) */
    PL_MIX_SUM_1_OVER_SQRT_N = 1, /* 1/sqrt(N), lauter */
    PL_MIX_AUTO_AGC          = 2  /* langsamer AGC (300 ms) auf Eingangs-RMS */
} PL_VoiceMix;

/* pitchReference (identisch zu PL_PitchReference / Choice-Indizes, WP-118). */
#define PL_POLY_REF_SNAP_TO_NOTE ( 0 )
#define PL_POLY_REF_FIXED_A4     ( 1 )

/* WP-96: Grenzen der beiden Detektor-Werkzeuge. Detector Sync ist ein
 * Ziel-Latenz-Lookahead (0 = aus, 0..80 ms); Wet Attack Swell blendet nur den
 * Wet-Bus weich ein (0 = aus, 0..60 ms, 0 Samples Extra-Latenz). */
#define PL_POLY_SYNC_MAX_MS      ( 80.0f )
#define PL_POLY_SWELL_MAX_MS     ( 60.0f )

/* WP-96b: Betriebsart des Detector Sync.
 *   OFF    = kein Lookahead (bit-identischer Bypass)
 *   AUTO   = Zielwert kommt aus der Detektor-Geometrie (detectorSyncAutoMs)
 *   MANUAL = Zielwert kommt aus dem Regler (detectorSyncMs)
 * In Modi ohne Tonhoehenabhaengigkeit (Free, MIDI Mono/Poly + Fixed Root) ist
 * die wirksame Zusatzverzoegerung zusaetzlich immer 0. */
#define PL_POLY_SYNC_OFF         ( 0 )
#define PL_POLY_SYNC_AUTO        ( 1 )
#define PL_POLY_SYNC_MANUAL      ( 2 )

typedef struct PL_PolyEngine PL_PolyEngine;

PL_PolyEngine* pl_poly_engine_create(void);
void           pl_poly_engine_destroy(PL_PolyEngine** eng);

/* (Re-)Konfiguration ausschliesslich im Nicht-Audio-Thread (Allokation). */
void pl_poly_engine_prepare(PL_PolyEngine* eng, double sampleRate,
                            int nChannels, int maxBlock);
void pl_poly_engine_reset(PL_PolyEngine* eng);

/* Bulk parameter transfer (WP-121 Stage 2). Applies the exact same setters
 * in the exact same order as pl_poly_swap's historic apply_params() /
 * build_engine(). Allocation-/lock-free; apply_build_config() must run before
 * pl_poly_engine_prepare(). */
void pl_poly_engine_apply_live_params(PL_PolyEngine* eng,
                                      const PL_EngineLiveParams* p);
void pl_poly_engine_apply_build_config(PL_PolyEngine* eng,
                                       const PL_EngineBuildConfig* cfg);

/* Carbon 3 (T3-2): Effective STFT FFT size scaled to sample rate so
 * physical window length (~ms) and harmonic bin resolution stay consistent
 * at 88.2/96 kHz (x2) and 176.4/192 kHz (x4), clamped to 16384.
 * At <= 64 kHz (44.1/48 kHz), returns baseFftSize unchanged (bit-identical). */
int pl_poly_engine_effective_fft_size(int baseFftSize, double sampleRate);

/* FFT-Groesse/Oversampling der Stimmen-Engines (Nicht-Audio-Thread, wirksam
 * beim naechsten prepare). Default PL_POLY_FFT_SIZE/PL_POLY_OSAMP. */
void pl_poly_engine_set_fft_size(PL_PolyEngine* eng, int fftSize, int osamp);

/* WP-48b / Paket D / Paket F: waehlbarer Stimmen-Motor. 0 = Vocoder (Default),
 * 1 = PSOLA, 2 = pitch-synchrone FFT, 3 = WSOLA, 4 = Multi-Res FFT. Vor
 * prepare() setzen; die Latenz/Mischung folgt dem gewaehlten Motor. */
void pl_poly_engine_set_motor(PL_PolyEngine* eng, int motor);
int  pl_poly_engine_get_motor(const PL_PolyEngine* eng);

/* Paket D: Unvoiced-/Transienten-Bypass fuer PSOLA, WSOLA und Pitch-Sync FFT
 * (Default 1 = aktiv; wirkt nie im Phase Vocoder). */
void pl_poly_engine_set_transient_bypass(PL_PolyEngine* eng, int enabled);
int  pl_poly_engine_get_transient_bypass(const PL_PolyEngine* eng);

/* Paket G/H: Beatbox-/Gesangs-Trennung vor den Stimmen.
 * 0 = Aus (Default, 0 ms Extra-Latenz, bit-identisch), 1 = Nativ (DSP),
 * 2..1+M = NN-Modell. Vor prepare() setzen; ein Live-Wechsel Nativ <-> NN
 * aendert nur den Separator-Modus (keine Latenz, kein Rebuild). */
void pl_poly_engine_set_beatbox_bypass(PL_PolyEngine* eng, int mode);
int  pl_poly_engine_get_beatbox_bypass(const PL_PolyEngine* eng);

/* Pitch-synchrone FFT: Fensterobergrenze in ms (vor prepare setzen). Sie legt
 * FFT-Groesse und gemeldete Latenz fest. */
void pl_poly_engine_set_psync_window_ms(PL_PolyEngine* eng, int windowMs);
int  pl_poly_engine_get_psync_window_ms(const PL_PolyEngine* eng);

/* WP-96 Teil A: Detector Sync (Ziel-Latenz-Lookahead).
 * Verzoegert NUR das Mono-Sample, das in den internen Eingangs-FIFO geht, um
 * max(0, Ziel-Samples - Motor-Grundlatenz), gedeckelt durch PL_MIX_MAX_LATENCY
 * und den vorallokierten syncRing. Der Detektor liest weiter den unverzoegerten
 * Eingang; die Gesamt-Latenz wird ausschliesslich ueber pl_poly_engine_get_latency
 * (poly_latency) gemeldet. 0 ms = exakter Bypass. Vor prepare() setzen. */
void  pl_poly_engine_set_detector_sync_ms(PL_PolyEngine* eng, float syncMs);
float pl_poly_engine_get_detector_sync_ms(const PL_PolyEngine* eng);
/* WP-96b: Betriebsart (PL_POLY_SYNC_OFF/AUTO/MANUAL), automatisches Ziel und
 * die modusabhaengige Freigabe (0 in Free / Fixed Root). Alle drei vor
 * prepare() setzen; die wirksame Verzoegerung wird dort gecacht. */
void  pl_poly_engine_set_detector_sync_mode(PL_PolyEngine* eng, int mode);
int   pl_poly_engine_get_detector_sync_mode(const PL_PolyEngine* eng);
void  pl_poly_engine_set_detector_sync_auto_ms(PL_PolyEngine* eng, float autoMs);
float pl_poly_engine_get_detector_sync_auto_ms(const PL_PolyEngine* eng);
void  pl_poly_engine_set_sync_active_for_mode(PL_PolyEngine* eng, int active);
int   pl_poly_engine_get_sync_active_for_mode(const PL_PolyEngine* eng);
/* Wirksame (in prepare gecachte) Zusatzverzoegerung in Samples. */
int   pl_poly_engine_get_sync_delay_samples(const PL_PolyEngine* eng);

/* WP-96 Teil B: Wet Attack Swell (nur Wet-Bus, 0 Samples Extra-Latenz).
 * Live atomar; 0 ms = exakter Bypass. `driven` ist der blockweise
 * Detektor-Modus (Scale / MIDI Chord / MIDI Mono|Poly ohne Fixed Root). */
void  pl_poly_engine_set_wet_attack_swell_ms(PL_PolyEngine* eng, float swellMs);
float pl_poly_engine_get_wet_attack_swell_ms(const PL_PolyEngine* eng);
void  pl_poly_engine_set_detector_driven(PL_PolyEngine* eng, int driven);

void  pl_poly_engine_set_max_voices(PL_PolyEngine* eng, int maxVoices);
void  pl_poly_engine_set_mix_mode(PL_PolyEngine* eng, int mode);
void  pl_poly_engine_set_dry_wet(PL_PolyEngine* eng, float wet01);
void  pl_poly_engine_set_spread(PL_PolyEngine* eng, float spread01);
void  pl_poly_engine_set_reference(PL_PolyEngine* eng, int refMode);
/* WP-118: Unified Pitch Snap (0..100 %, Default 100 %) und Pitch Pull
 * (0..4 s, Default 0 = Aus) fuer MIDI Mono/Poly (Target Note). Wirken nur
 * zusammen mit PL_POLY_REF_SNAP_TO_NOTE; 100 % Pitch Snap bleibt bit-identisch
 * zum bisherigen Target Note. Atomare Spiegel, allokations-/lockfrei. */
void  pl_poly_engine_set_pitch_snap(PL_PolyEngine* eng, float snapPct);
float pl_poly_engine_get_pitch_snap(const PL_PolyEngine* eng);
void  pl_poly_engine_set_pitch_pull(PL_PolyEngine* eng, float pullSec);
float pl_poly_engine_get_pitch_pull(const PL_PolyEngine* eng);
void  pl_poly_engine_set_a4(PL_PolyEngine* eng, float a4Hz);
/* Referenz-Note des Fixed-Modus (MIDI-Note 0..127, Default 69 = A4). Wirkt
 * nur im Modus PL_POLY_REF_FIXED_A4: (440/a4)*2^((note-ref)/12). */
void  pl_poly_engine_set_fixed_reference_note(PL_PolyEngine* eng, int note);
void  pl_poly_engine_set_detected_f0(PL_PolyEngine* eng, float f0, int voiced);
void  pl_poly_engine_set_detected_f0_ex(PL_PolyEngine* eng, float f0,
                                        int voiced, int onset);
void  pl_poly_engine_set_glide_ms(PL_PolyEngine* eng, float ms);

/* WP-92: Choir Tone auf dem Wet-Bus (dB, -12..+12, Default 0 = Bypass).
 * Die Werte werden gespiegelt und an die PL_Mix-Instanz weitergereicht; die
 * Glaettung laeuft im Audio-Pfad. Keine Allokation, kein Lock. */
void  pl_poly_engine_set_choir_bass_db(PL_PolyEngine* eng, float db);
void  pl_poly_engine_set_choir_air_db(PL_PolyEngine* eng, float db);

/* WP-92: Portamento-Betriebsart (PL_PORTAMENTO_OFF/LEGATO/ALWAYS). Wird
 * gespiegelt und in prepare() an den Voice-Pool vererbt. Nur Control-Thread;
 * keine Allokation, kein Lock. */
void  pl_poly_engine_set_portamento_mode(PL_PolyEngine* eng, int mode);
int   pl_poly_engine_get_portamento_mode(const PL_PolyEngine* eng);

/* WP-100: Voice-Unison / adaptives Voice-Fill. `monoMode` = 1 fuer MIDI Mono
 * (Kopien sofort starten), 0 fuer MIDI Poly (Fill wartet die Entprellung ab).
 * Spiegel + Weitergabe an den Voice-Pool; allokations-/lockfrei. */
void  pl_poly_engine_set_unison_mode(PL_PolyEngine* eng, int mode,
                                     int monoMode);
int   pl_poly_engine_get_unison_mode(const PL_PolyEngine* eng);
/* Sofortiger Abgleich (forceNow = 1), z.B. beim Reconfigure-Neuaufbau. */
void  pl_poly_engine_reconcile_unison_now(PL_PolyEngine* eng);
/* 1, wenn die Stimme eine Unison-Kopie ist. Diagnose/Tests. */
int   pl_poly_engine_voice_is_clone(const PL_PolyEngine* eng, int v);

/* Betriebsart (WP-45 / Paket E.3): Identity Phase Locking aller
 * Stimmen-Engines dieses Verbunds: 0 = Aus, 1 = Phase-Lock, 2 = Gebiet.
 * Wird gespiegelt und in prepare() auf die vorallokierten Stimmen angewendet.
 * Nur Control-Thread (service()/prepare). */
void  pl_poly_engine_set_phase_lock_mode(PL_PolyEngine* eng, int mode);

/* Experimentelle Betriebsart der Formant-Stufe (WP-60) aller Stimmen-Engines
 * dieses Verbunds: 0 = Ignore, 1 = Preserve, 2 = Remove. Wird gespiegelt und
 * in prepare() auf die vorallokierten Stimmen angewendet. Nur Control-Thread. */
void  pl_poly_engine_set_formant_mode(PL_PolyEngine* eng, int mode);

/* Paket H: Formant-NN-Modellwahl (0 = Nativ, >=1 = Modell). Live wirksam
 * (Zeigerwechsel), fuer neue Engines gespiegelt. Nur Control-Thread. */
void pl_poly_engine_set_formant_model(PL_PolyEngine* eng, int modelIndex);
int  pl_poly_engine_get_formant_model(const PL_PolyEngine* eng);

/* WP-111: optionaler zentrierter LPC-Lookahead (+6,7 ms) auf den vier
 * LPC-Motoren (0 ms/ignoriert im Phase Vocoder). Strukturelle Konfiguration:
 * VOR prepare() setzen; ein Wechsel laeuft ueber den Poly-Swap-Rebuild. */
void pl_poly_engine_set_formant_lookahead(PL_PolyEngine* eng, int enabled);
int  pl_poly_engine_get_formant_lookahead(const PL_PolyEngine* eng);

/* WP-62: Formant-Shift-Ratio 0..1 im LPC-Pfad. 1.0 = Huelle bleibt stehen
 * (Formant-Erhalt), 0.0 = sie wandert mit der Tonhoehe. Wird gespiegelt und
 * in prepare() angewendet. Nur Control-Thread. */
void  pl_poly_engine_set_formant_shift(PL_PolyEngine* eng, double ratio);

/* WP-70a: Praegestaerke der Formant-Stufe 0..1 (1.0 = Erhalt, 0.0 = neutral).
 * Wird als Pol-Daempfung gerechnet, nicht als Dry/Wet-Mix. */
void  pl_poly_engine_set_formant_mix(PL_PolyEngine* eng, double mix);

/* WP-62-Rest: LPC-Ordnung (4..64). Kein Umbau/keine Allokation; wirkt im
 * LPC-Pfad ueber die Schleifengrenzen. Wird gespiegelt und in prepare()
 * angewendet. Nur Control-Thread. */
void  pl_poly_engine_set_lpc_order(PL_PolyEngine* eng, int order);

/* Globaler Halbton-Offset (Parameter pitchSemitones). Addiert sich auf alle
 * klingenden Noten; intern wird 2^(semitones/12) gebildet und auf 0.125..16.0
 * begrenzt. */
void  pl_poly_engine_set_pitch_offset_semitones(PL_PolyEngine* eng, float semitones);

/* Paket M: MIDI-Expressivitaet (Velocity, Mod-Wheel-Vibrato, Aftertouch). */
void  pl_poly_engine_set_velocity_depth(PL_PolyEngine* eng, float depth01);
void  pl_poly_engine_set_mod_depth_cents(PL_PolyEngine* eng, float cents);
void  pl_poly_engine_set_aftertouch_mode(PL_PolyEngine* eng, int mode);
void  pl_poly_engine_set_mod_wheel(PL_PolyEngine* eng, float val01);
void  pl_poly_engine_set_channel_pressure(PL_PolyEngine* eng, float val01);
void  pl_poly_engine_set_poly_aftertouch(PL_PolyEngine* eng, int note, float val01);

/* WP-114: per-voice ADSR envelope for MIDI notes. Mirrored for rebuilds and
 * forwarded live to the voice pool; allocation-/lock-free, no rebuild. */
void  pl_poly_engine_set_env_adsr(PL_PolyEngine* eng, float attackMs,
                                  float decayMs, float sustainPct,
                                  float releaseMs);

/* WP-114c/WP-114d: enable per-voice ADSR for Harmony slots (MIDI Chord and
 * Scale; 0 in Fixed Stack/Free/Sidechain). Mirrored for rebuilds,
 * allocation-/lock-free. */
void  pl_poly_engine_set_harmony_env_enabled(PL_PolyEngine* eng, int enabled);

/* WP-114d: klickfreier ADSR-Re-Attack auf den markierten, bereits klingenden
 * Harmony-Slots (MIDI Chord/Scale). No-Op bei Default-ADSR oder deaktiviertem
 * Harmony-Env; kein Alloc, kein Lock. */
void  pl_poly_engine_retrigger_harmony_slots(PL_PolyEngine* eng,
                                             uint16_t slotMask);

/* WP-114: override the mono stream pushed into the dry delay ring for the
 * next process() call (live microphone while the wet engine processes the
 * frozen loop). NULL / nSamples <= 0 restores the normal in[0] dry feed.
 * Consumed and cleared by pl_poly_engine_process(). Zero overhead when NULL. */
void  pl_poly_engine_set_dry_override(PL_PolyEngine* eng,
                                      const float* dryMono, int nSamples);

/* --- Gate-Wunsch von aussen (WP-46 Schritt 2) ------------------------------
 * Bisher leitet die Engine das Wet-Gate selbst aus der Zahl klingender Stimmen
 * ab. Fuer FREE ("immer offen") und REFERENCE ("nur bei tonalem Eingang")
 * reicht das nicht. Der Wunsch ist pro Block setzbar:
 *
 *   PL_POLY_GATE_NEUTRAL       0 = aus den Stimmen ableiten (Default/heutig)
 *   PL_POLY_GATE_FORCE_OPEN    1 = Gate offen erzwingen
 *   PL_POLY_GATE_FORCE_CLOSED  2 = Gate geschlossen erzwingen
 *
 * Der Wert liegt als atomarer Spiegel im Zustand: gesetzt wird er vom
 * Control-Thread, gelesen einmal pro process()-Block im Audio-Pfad (kein Lock,
 * keine Allokation, kein String-Lookup). Das Oeffnen/Schliessen benutzt die
 * vorhandene 10-ms-Gate-Blende der PL_Mix-Instanz (PL_MIX_GATE_FADE_MS) -
 * damit entsteht keine zweite Konstante mit anderem Verhalten. Der Dry-Anteil
 * bleibt ungegated.
 *
 * Warum Setter statt Feld im Block-Kontext: einen Block-Kontext (PL_EngineBlock)
 * gibt es im Projekt nicht, und alle uebrigen Engine-Parameter (dryWet, spread,
 * refMode, pitchSemitones) laufen als Setter mit atomarem Spiegel. Der
 * Gate-Wunsch passt damit in dasselbe Muster, laesst die process()-Signatur
 * unveraendert und ist im Audio-Pfad genauso billig. */
#define PL_POLY_GATE_NEUTRAL      ( 0 )
#define PL_POLY_GATE_FORCE_OPEN   ( 1 )
#define PL_POLY_GATE_FORCE_CLOSED ( 2 )
/* WP-46 Schritt 5: Gate folgt dem Analyse-Flag "Eingangssignal ist tonal"
 * (voiced). REFERENCE nutzt das: bei untonalem Eingang schliesst das Tor, bei
 * tonalem oeffnet es - mit derselben 10-ms-Blende wie oben. Default bleibt
 * PL_POLY_GATE_NEUTRAL (aus den Stimmen ableiten), also bit-identisch. */
#define PL_POLY_GATE_FROM_VOICED  ( 3 )

void  pl_poly_engine_set_gate_override(PL_PolyEngine* eng, int wish);
int   pl_poly_engine_get_gate_override(const PL_PolyEngine* eng);

/* --- Externer Faktor-Override einer Stimme (WP-46 Schritt 5) --------------
 * valid != 0: die Engine setzt diese Stimme auf factor (plus globalen
 * Halbton-Offset) statt den Faktor aus der Note zu berechnen. REFERENCE
 * schreibt so den bereits berechneten Referenzfaktor direkt in die Stimme;
 * a4/Referenznote bleiben wirkungslos.
 * valid == 0 (Default): neutral, bisheriges Verhalten (Notenmathematik).
 * Keine Allokation, kein Lock. Der Wert liegt in der Stimme (Voice-Pool), der
 * Swap-Layer spiegelt ihn fuer neue Engines. */
void  pl_poly_engine_set_voice_factor_override(PL_PolyEngine* eng, int voice,
                                               float factor, int valid);

/* WP-81a: Skalen-Harmonizer. Feste Rollen-Slots 0..nVoices-1 bekommen Ziel-
 * Note und Faktor; freie/ausklingende Slots werden klickfrei aktiviert,
 * ueberzaehlige Slots in die 20-ms-Release-Blende geschickt. Kein Alloc,
 * kein Lock; der Audio-Thread ruft dies pro Block auf. */
void  pl_poly_engine_set_harmony_voices(PL_PolyEngine* eng, int nVoices,
                                        const int* targetNotes,
                                        const float* factors);

/* WP-81a: alle Harmonizer-Slots freigeben und Overrides neutralisieren
 * (Moduswechsel). Kein Alloc, kein Lock. */
void  pl_poly_engine_clear_harmony_voices(PL_PolyEngine* eng);

/* WP-82: Voice-Humanizing (Mikro-Timing, Drift, Onset-Scoop, Dynamik).
 * Atomarer Parameter-Spiegel; wird einmal pro Block in die Humanize-Instanz
 * uebernommen. amount <= 0 haelt den Audio-Pfad bit-identisch. Kein Lock. */
void  pl_poly_engine_set_humanize(PL_PolyEngine* eng,
                                  const PL_HumanizeParams* p);
/* Live-Telemetrie je Stimme (0..PL_HUMANIZE_MAX_VOICES-1), reine Anzeige.
 * WP-98: dritter Zeiger (Formant-Versatz in %) ist optional (NULL erlaubt).
 * WP-99d: vierter Zeiger (Voice-Dynamics-Gain, 1.0 bei Bypass) optional. */
void  pl_poly_engine_get_humanize_telemetry(const PL_PolyEngine* eng,
                                            float* outCents8,
                                            float* outDelayMs8,
                                            float* outFormantPct,
                                            float* outGain);

/* WP-81d: mittig verankerte Chor-Positionen. `pans[v]` ist der Einheitswert
 * (-1..+1) aus PL_HarmonyResult; die Engine skaliert ihn pro Block mit
 * `Stereo Spread`. Nur fuer Scale / MIDI Chord; MIDI Poly bleibt unberuehrt
 * (dort ist harmonyPanActive == 0 und es gilt exakt die pitch-basierte
 * Verteilung). Kein Alloc, kein Lock, Audio-Thread. */
void  pl_poly_engine_set_harmony_pans(PL_PolyEngine* eng, int nVoices,
                                      const float* pans);
void  pl_poly_engine_clear_harmony_pans(PL_PolyEngine* eng);

/* --- Wirksame Stimmenbegrenzung (WP-46 Schritt 2) -------------------------
 * maxVoices bleibt der gewuenschte Parameterwert. Zusaetzlich laesst sich eine
 * harte Obergrenze setzen, damit die Ein-Stimmen-Modi (FREE/REFERENCE/
 * MIDI_MONO) spaeter mit genau EINER wirksamen Stimme rechnen koennen, ohne den
 * Pool umzubauen:
 *   ceiling == 0 : neutral (nur maxVoices wirkt, Default/heutiges Verhalten)
 *   ceiling >= 1 : min(maxVoices, ceiling) ist wirksam
 * Eine Reduktion schneidet hart ab (kein Fade). Kein Lock, keine Allokation. */
void  pl_poly_engine_set_voice_ceiling(PL_PolyEngine* eng, int ceiling);

/* Gewuenschter Parameterwert (maxVoices). */
int   pl_poly_engine_get_max_voices(const PL_PolyEngine* eng);
/* WIRKSAME Obergrenze (min(maxVoices, ceiling) bzw. maxVoices bei neutral) -
 * getrennt vom gewuenschten Parameterwert, z. B. fuer die spaetere Anzeige. */
int   pl_poly_engine_get_effective_max_voices(const PL_PolyEngine* eng);

/* Gemeldete Latenz in Samples aus der zentralen Quelle pl_latency_samples()
 * (PL_LATENCY_FRAME + konfigurierte FFT, osamp- und kanalunabhaengig). */
int   pl_poly_engine_get_latency(const PL_PolyEngine* eng);

/* Audit E / P1.8b: EINZIGE Nominal-Latenzformel des Repos (Engine + Presets).
 * Berechnet die erwartete Latenz fuer eine Konfiguration, ohne eine Engine
 * zu bauen. `formantMode` ist Teil der stabilen Signatur (Lookahead wirkt
 * unabhaengig vom Formant-Modus auf den vier LPC-Motoren). */
int   pl_poly_engine_nominal_latency_for_config(
          int motor, int fftSize, int psyncWindowMs, double sampleRate,
          int beatboxEnabled, int formantLookahead, int formantMode,
          int pitchSource, int detectorSyncMode, float detectorSyncMs);

/* Audit D6/D7 Diagnose: samplerate-skalierte WSOLA-Unison-Resync-Geometrie
 * (Crossfade-Samples, Match-Frames). */
void  pl_poly_engine_get_wsola_resync(const PL_PolyEngine* eng,
                                      int* samplesOut, int* matchFramesOut);

/* Note-Events (sample-genau: Aufruf zwischen zwei process()-Segmenten).
 * pl_poly_engine_note_on liefert die belegte Stimme (>=0) oder -1; der
 * Rueckgabewert erlaubt dem Swap-Layer, den Noten-Spiegel zu pflegen. */
int   pl_poly_engine_note_on(PL_PolyEngine* eng, int note, int velocity);
void  pl_poly_engine_note_off(PL_PolyEngine* eng, int note);
void  pl_poly_engine_all_notes_off(PL_PolyEngine* eng);
/* WP-87b: channel / noteId-scoped note, release and expression events.
 * With channel == 0 && noteId == 0 && initTuneSemis == 0 they are exact
 * legacy-equivalent. Allocation-/lock-free, audio thread. */
int pl_poly_engine_note_on_expr(PL_PolyEngine* eng, int note, int velocity, int channel,
                                int32_t noteId, float initTuneSemis);
void pl_poly_engine_note_off_expr(PL_PolyEngine* eng, int note, int channel, int32_t noteId);
void pl_poly_engine_set_voice_tuning_expr(PL_PolyEngine* eng, int note, int channel, int32_t noteId,
                                          float tuneSemis, int snapNow);
void pl_poly_engine_set_voice_pressure_expr(PL_PolyEngine* eng, int note, int channel,
                                            int32_t noteId, float pressure01);

/* Dauerhaft gehaltene Note ohne eingehendes MIDI-Ereignis (WP-46 Schritt 3,
 * FREE-Pfad). Idempotent: klingt die Note bereits, wird nur der Ziel-Faktor
 * nachgezogen. Wird sie durch Panik/All-Notes-Off/Event-Ueberlauf entfernt,
 * setzt der naechste Aufruf sie wieder. Allokations- und lockfrei. */
int   pl_poly_engine_hold_note(PL_PolyEngine* eng, int note);
/* Loest die gehaltene Note (Wechsel aus FREE). */
void  pl_poly_engine_release_hold(PL_PolyEngine* eng, int note);

/* Stimmen-Uebernahme fuer die Ein-Stimmen-Modi (WP-49): eine laufende oder
 * ausklingende Stimme bekommt Note und Ziel-Faktor, ohne neue Stimme, ohne
 * Verdraengungsblende und ohne erneutes Einschwingen. Der Tonhoehenwechsel
 * folgt der Glide-Glaettung (glideMs); bei 0 steht der Faktor sofort.
 * Rueckgabe: Stimmen-Index oder -1 (keine Stimme aktiv -> erster Ton aus der
 * Stille; der Aufrufer startet dann regulaer per note_on). Kein Alloc/Lock. */
int   pl_poly_engine_note_takeover(PL_PolyEngine* eng, int note);
int   pl_poly_engine_note_takeover_vel(PL_PolyEngine* eng, int note, int velocity);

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
/* Paket I.4: exakt zuletzt an die Pitch-Engine gegebener Faktor (inkl.
 * Modulation), 0.0 fuer IDLE/PRIMING. Reine Telemetrie, kein Klangeingriff. */
float pl_poly_engine_voice_factor(const PL_PolyEngine* eng, int v);
int   pl_poly_engine_voice_direct_active(const PL_PolyEngine* eng, int v);
float pl_poly_engine_voice_gain(const PL_PolyEngine* eng, int v);
/* Pan-Gain einer Stimme auf Kanal ch (0..1); Nachweis pro-Stimme-Panning. */
float pl_poly_engine_voice_pan(const PL_PolyEngine* eng, int v, int ch);

/* WP-75 (Diagnose/UI): Quell-k, NN-k und wirksamer Faktor der aktiven
 * Stimmen. Nur lesend, allokationsfrei. Rueckgabe = Anzahl gueltiger k. */
int pl_poly_engine_get_formant_diag(const PL_PolyEngine* eng, float* srcK,
                                    float* nnK, int maxK, float* factorOut);
int pl_poly_engine_get_formant_src_diag(const PL_PolyEngine* eng, float* srcK,
                                        int maxK, float* factorOut,
                                        long long* timeOut, int* activeOut);
int pl_poly_engine_compute_formant_nn_diag(const PL_PolyEngine* eng,
                                           const float* srcK, int nSrcK,
                                           float factor, long long lpcTime,
                                           int lpcActive, float* nnK,
                                           int maxNnK);
/* Aktuell geglaetteter Pitch-Faktor einer Stimme (Diagnose/Glide-Nachweis). */
float pl_poly_engine_voice_smoothed_factor(const PL_PolyEngine* eng, int v);
float pl_poly_engine_last_wet_rms(const PL_PolyEngine* eng);
/* Aktueller Wet-Gate-Gain 0..1 (1 = offen), reine Diagnose (WP-46). */
float pl_poly_engine_gate_gain(const PL_PolyEngine* eng);

/* WP-DPF-UI (nur Diagnose, additiv, keine Verhaltensaenderung):
 *  - bb_harm_rms / bb_perc_rms : RMS des letzten Beatbox-Hops (0 bei Aus)
 *  - agc_gain                  : aktueller AUTO_AGC-Regelwert (linear)
 *  - tb_env_peak               : Peak der TransientBypass-Huellkurve (letzter Hop)
 *  - voice_burst_gain(v)       : LPC-Attack-Guard-Faktor der Stimme v (0.02..1)
 * Alle Werte werden im Audio-Thread in entspannte Atomics geschrieben und
 * sind aus jedem Thread lesbar. */
float pl_poly_engine_bb_harm_rms(const PL_PolyEngine* eng);
float pl_poly_engine_bb_perc_rms(const PL_PolyEngine* eng);
float pl_poly_engine_agc_gain(const PL_PolyEngine* eng);
float pl_poly_engine_tb_env_peak(const PL_PolyEngine* eng);
float pl_poly_engine_voice_burst_gain(const PL_PolyEngine* eng, int voice);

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

/* Paket F.1c: Multi-Res Short-FFT-Wahl (vor prepare) & Live-Split-Hz. */
void  pl_poly_engine_set_multires_short_fft(PL_PolyEngine* eng, int shortChoice);
int   pl_poly_engine_get_multires_short_fft(const PL_PolyEngine* eng);
void  pl_poly_engine_set_multires_split_hz(PL_PolyEngine* eng, float splitHz);
float pl_poly_engine_get_multires_split_hz(const PL_PolyEngine* eng);

#ifdef __cplusplus
}
#endif

#endif /* PL_POLY_ENGINE_H_INCLUDED */
