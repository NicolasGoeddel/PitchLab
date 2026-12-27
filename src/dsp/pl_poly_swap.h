/*
 * PitchLab - Poly-Swap (Teil A: FFT-/Oversampling-Anbindung der Poly-Engine)
 *
 * Kapselt ZWEI PL_PolyEngine-Instanzen und tauscht sie bei einer Aenderung von
 * FFT-Groesse/Oversampling klickfrei aus:
 *
 *   Message-Thread : pl_poly_swap_reconfigure() baut die neue Engine
 *                    (ALLE Stimmen) vollstaendig auf, uebernimmt den
 *                    Noten-Zustand und veroeffentlicht sie atomar.
 *   Audio-Thread   : pl_poly_swap_process() fuellt die neue Instanz budgetiert
 *                    (hoechstens maxBlock Samples pro Callback) aus der
 *                    juengsten Eingangs-Historie vor (kein Aussetzer). Erst
 *                    wenn das Priming vollstaendig ist, wird alt->neu ueber
 *                    ~15 ms geblendet. Bis dahin bleibt die alte Engine allein
 *                    hoerbar; die Aktivierung (und damit die gemeldete Latenz)
 *                    erfolgt erst zu diesem Zeitpunkt.
 *   Message-Thread : pl_poly_swap_collect_garbage() gibt die ausgemusterte
 *                    Instanz frei (NIE im Audio-Callback).
 *
 * Garantien:
 *  - Keine Allokation, kein Locking, kein Logging im Audio-Pfad.
 *  - Noten ueberleben den Swap (Neu-Trigger in Stimmen-Reihenfolge ->
 *    gleiche Stimme/Note-Zuordnung, gleiches Panning).
 *  - Rekonfiguration ist ein verlustfreier, selbstheilender Wunsch-Zustand:
 *    reconfigure() setzt nur desiredFft/desiredOsamp/desiredSeq++; gebaut wird
 *    im Service bis "Soll == Ist". Latenz (FRAME + FFT, osamp-unabhaengig) wird
 *    erst nach erfolgreichem Build auf den neuen Wert gemeldet.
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
/* WP-118: Unified Pitch Snap/Pull (Mirror + active engine, like swell). */
void  pl_poly_swap_set_pitch_snap(PL_PolySwap* s, float snapPct);
float pl_poly_swap_get_pitch_snap(const PL_PolySwap* s);
void  pl_poly_swap_set_pitch_pull(PL_PolySwap* s, float pullSec);
float pl_poly_swap_get_pitch_pull(const PL_PolySwap* s);
void pl_poly_swap_set_a4(PL_PolySwap* s, float a4Hz);
/* Fixed-Modus: Referenz-Note (0..127, Default 69 = A4). */
void pl_poly_swap_set_fixed_reference_note(PL_PolySwap* s, int note);
void pl_poly_swap_set_detected_f0(PL_PolySwap* s, float f0, int voiced);
void pl_poly_swap_set_detected_f0_ex(PL_PolySwap* s, float f0,
                                     int voiced, int onset);
void pl_poly_swap_set_glide_ms(PL_PolySwap* s, float ms);

/* WP-92: Choir Tone (Wet-Bus-Shelves, dB) und Portamento-Modus. Gespiegelt,
 * damit jede neu gebaute Engine sie erbt; die aktive Engine bekommt sie
 * sofort. Keine Allokation, kein Lock. */
void  pl_poly_swap_set_choir_bass_db(PL_PolySwap* s, float db);
float pl_poly_swap_get_choir_bass_db(const PL_PolySwap* s);
void  pl_poly_swap_set_choir_air_db(PL_PolySwap* s, float db);
float pl_poly_swap_get_choir_air_db(const PL_PolySwap* s);
void  pl_poly_swap_set_portamento_mode(PL_PolySwap* s, int mode);
int   pl_poly_swap_get_portamento_mode(const PL_PolySwap* s);

/* WP-100: Voice-Unison / Voice-Fill spiegeln und an die aktive Engine
 * weiterreichen. `monoMode` = 1 in MIDI Mono. Allokations-/lockfrei. */
void  pl_poly_swap_set_unison_mode(PL_PolySwap* s, int mode, int monoMode);
int   pl_poly_swap_get_unison_mode(const PL_PolySwap* s);
void pl_poly_swap_set_pitch_offset_semitones(PL_PolySwap* s, float semitones);

/* Paket M: MIDI-Expressivitaet (Velocity, Mod-Wheel-Vibrato, Aftertouch). */
void pl_poly_swap_set_velocity_depth(PL_PolySwap* s, float depth01);
void pl_poly_swap_set_mod_depth_cents(PL_PolySwap* s, float cents);
void pl_poly_swap_set_aftertouch_mode(PL_PolySwap* s, int mode);
void pl_poly_swap_set_mod_wheel(PL_PolySwap* s, float val01);
void pl_poly_swap_set_channel_pressure(PL_PolySwap* s, float val01);
void pl_poly_swap_set_poly_aftertouch(PL_PolySwap* s, int note, float val01);

/* WP-114: per-voice ADSR mirror (inherited by new builds, applied live to
 * active/pending engines; no rebuild). */
void pl_poly_swap_set_env_adsr(PL_PolySwap* s, float attackMs, float decayMs,
                               float sustainPct, float releaseMs);

/* WP-114c/WP-114d: per-voice ADSR for Harmony slots (MIDI Chord / Scale;
 * 0 elsewhere). Lock-free atomic mirror, inherited by rebuilds, no rebuild. */
void pl_poly_swap_set_harmony_env_enabled(PL_PolySwap* s, int enabled);

/* WP-114d: klickfreier ADSR-Re-Attack auf bereits klingende Harmony-Slots.
 * Audio-Thread, allokations-/lockfrei. */
void pl_poly_swap_retrigger_harmony_slots(PL_PolySwap* s, uint16_t slotMask);

/* WP-114: live microphone stream for the Dry delay ring of the next
 * pl_poly_swap_process() call (frozen stream stays on the wet path). */
void pl_poly_swap_set_dry_override(PL_PolySwap* s, const float* dryMono,
                                   int nSamples);

/* Betriebsart (WP-45 / Paket E.3): Phase-Lock und Abbildung der Synthese.
 * Modi 0 = Aus, 1 = Phase-Lock, 2 = Gebiet.
 * Setzt den Spiegel fuer
 * kuenftige Builds UND die aktuell aktive Engine. Nur Control-Thread
 * (service()/prepare); atomar, allokationsfrei. */
void pl_poly_swap_set_phase_lock_mode(PL_PolySwap* s, int mode);

/* Experimentelle Betriebsart der Formant-Stufe (WP-60): 0 = Ignore,
 * 1 = Preserve, 2 = Remove. Setzt den Spiegel fuer kuenftige Builds UND die
 * aktuell aktive Engine. Nur Control-Thread (service()/prepare); atomar,
 * allokationsfrei. */
void pl_poly_swap_set_formant_mode(PL_PolySwap* s, int mode);

/* WP-62: Formant-Shift-Ratio 0..1 (1.0 = Huelle bleibt, 0.0 = wandert mit).
 * Atomar gespiegelt; neu gebaute Engines erben den Wert. */
void pl_poly_swap_set_formant_shift(PL_PolySwap* s, double ratio);
double pl_poly_swap_get_formant_shift(const PL_PolySwap* s);

/* WP-70a: Praegestaerke der Formant-Stufe 0..1 (1.0 = Erhalt, 0.0 = neutral). */
void   pl_poly_swap_set_formant_mix(PL_PolySwap* s, double mix);
double pl_poly_swap_get_formant_mix(const PL_PolySwap* s);

/* WP-82/WP-110b: Voice-Humanizing. Der Parameter-Spiegel wird atomar gefuehrt, sofort
 * auf die aktive Engine angewandt und von jedem Reconfigure-Build geerbt.
 * Jeder Thread, allokations-/lockfrei. */
void pl_poly_swap_set_humanize(PL_PolySwap* s, const PL_HumanizeParams* p);
/* Live-Telemetrie der aktiven Engine (0..15); reine Anzeige. WP-98: dritter
 * Zeiger (Formant-Versatz in %) ist optional (NULL erlaubt). WP-99d: vierter
 * Zeiger (Voice-Dynamics-Gain, 1.0 bei Bypass) optional. */
void pl_poly_swap_get_humanize_telemetry(const PL_PolySwap* s,
                                         float* outCents8,
                                         float* outDelayMs8,
                                         float* outFormantPct,
                                         float* outGain);

/* Paket H: Formant-NN-Modellwahl (0 = Nativ, >=1 = Modellindex + 1).
 * Reine Spiegel-/Zeigeroperation; wirkt sofort auf die aktive Engine und wird
 * von neu gebauten Engines geerbt. Keine Allokation, keine Latenzaenderung. */
void pl_poly_swap_set_formant_model(PL_PolySwap* s, int modelIndex);
int  pl_poly_swap_get_formant_model(const PL_PolySwap* s);

/* WP-62-Rest: LPC-Ordnung (4..64). Atomar gespiegelt, keine Allokation; neu
 * gebaute Engines erben den Wert. */
void pl_poly_swap_set_lpc_order(PL_PolySwap* s, int order);
int  pl_poly_swap_get_lpc_order(const PL_PolySwap* s);

/* WP-111: optionaler zentrierter LPC-Lookahead (+6,7 ms auf den vier
 * LPC-Motoren; 0 ms auf Phase Vocoder). Latenzaenderung -> Reconfigure-Wunsch
 * (desiredSeq++), neue Engine wird geprimt und klickfrei getauscht. */
void pl_poly_swap_set_formant_lookahead(PL_PolySwap* s, int enabled);
int  pl_poly_swap_get_formant_lookahead(const PL_PolySwap* s);

/* Gate-Wunsch und wirksame Stimmen-Obergrenze (WP-46 Schritt 2) auf die
 * aktive Engine und den Spiegel fuer kuenftige Builds. Nur Control-Thread
 * (service()/prepare); atomar. */
void pl_poly_swap_set_gate_override(PL_PolySwap* s, int wish);
void pl_poly_swap_set_voice_ceiling(PL_PolySwap* s, int ceiling);

/* Externer Faktor-Override je Stimme (WP-46 Schritt 5, REFERENCE).
 * valid != 0: die Stimme folgt factor (plus globalem Halbton-Offset) statt
 * der Notenmathematik; valid == 0 ist neutral (Default). Der Wert wird als
 * atomarer Spiegel gefuehrt und vom Audio-Thread zu Beginn jedes Blocks auf
 * die aktive Engine angewandt; ein Reconfigure-Build erbt ihn ebenfalls.
 * Kein Lock, keine Allokation. Aufruf aus dem Audio-Thread ist vorgesehen
 * (REFERENCE setzt ihn blockweise); der Control-Thread darf ihn zum
 * Zuruecksetzen ebenfalls setzen (nur Spiegel). */
void pl_poly_swap_set_voice_factor_override(PL_PolySwap* s, int voice,
                                            float factor, int valid);

/* WP-81a: Skalen-Harmonizer ueber den Swap-Layer. Setzt die festen Rollen-
 * Slots der aktiven Engine, spiegelt die Overrides fuer kuenftige Builds und
 * pflegt den Noten-Spiegel. Audio-Thread, allokations-/lockfrei. */
void pl_poly_swap_set_harmony_voices(PL_PolySwap* s, int nVoices,
                                     const int* targetNotes,
                                     const float* factors);

/* WP-81a: Harmonizer-Slots freigeben und alle Override-Spiegel neutralisieren
 * (Moduswechsel). Audio-/Control-Thread, allokations-/lockfrei. */
void pl_poly_swap_clear_harmony_voices(PL_PolySwap* s);

/* WP-81d: mittig verankerte Chor-Positionen (Scale / MIDI Chord). Der Spiegel
 * wird von neu gebauten Engines geerbt und sofort auf die aktive Engine
 * angewandt. Audio-Thread, allokations-/lockfrei. */
void pl_poly_swap_set_harmony_pans(PL_PolySwap* s, int nVoices,
                                   const float* pans);
void pl_poly_swap_clear_harmony_pans(PL_PolySwap* s);

/* Note-Events (Audio-Thread, sample-genau). Pflegen zusaetzlich den
 * Noten-Spiegel fuer den Erhalt ueber einen Swap hinweg. */
void pl_poly_swap_note_on(PL_PolySwap* s, int note, int velocity);
void pl_poly_swap_note_off(PL_PolySwap* s, int note);
void pl_poly_swap_all_notes_off(PL_PolySwap* s);
/* WP-87b: scoped note/expression passthroughs (legacy args = identical). */
int pl_poly_swap_note_on_expr(PL_PolySwap* s, int note, int velocity, int channel, int32_t noteId,
                              float initTuneSemis);
void pl_poly_swap_note_off_expr(PL_PolySwap* s, int note, int channel, int32_t noteId);
void pl_poly_swap_set_voice_tuning_expr(PL_PolySwap* s, int note, int channel, int32_t noteId,
                                        float tuneSemis, int snapNow);
void pl_poly_swap_set_voice_pressure_expr(PL_PolySwap* s, int note, int channel, int32_t noteId,
                                          float pressure01);

/* Stimmen-Uebernahme (WP-49, Ein-Stimmen-Modi): Note und Ziel-Faktor auf die
 * laufende Stimme, ohne neue Stimme, ohne Verdraengungsblende und ohne
 * erneutes Einschwingen. Der Noten-Spiegel fuer einen spaeteren Reconfigure-
 * Swap wird mitgefuehrt. Rueckgabe: Stimmen-Index oder -1 (keine Stimme aktiv;
 * der Aufrufer startet dann regulaer per note_on). Audio-Thread, kein Alloc. */
int  pl_poly_swap_note_takeover(PL_PolySwap* s, int note);
int  pl_poly_swap_note_takeover_vel(PL_PolySwap* s, int note, int velocity);

/* Dauerhaft gehaltene Note ohne eingehendes MIDI-Ereignis (WP-46 Schritt 3,
 * FREE-Pfad). Audio-Thread, allokations-/lockfrei, idempotent. Pflegt den
 * Noten-Spiegel, damit die Note einen Reconfigure-Swap ueberlebt. */
void pl_poly_swap_hold_note(PL_PolySwap* s, int note);
void pl_poly_swap_release_hold(PL_PolySwap* s, int note);

/* Setzt die Faktoren aller klingenden Stimmen sofort auf das aktuelle Ziel
 * (Snap). Wird fuer den schnellen Pitch-Bend genutzt (siehe
 * pl_poly_engine_snap_factors). */
void pl_poly_swap_snap_factors(PL_PolySwap* s);

/* Gemeldete Latenz = FRAME + AKTIVIERTE FFT (osamp-unabhaengig). Sie wird
 * erst gesetzt, wenn die neue Engine wirklich aktiv wird (Swap im Audio-Pfad),
 * niemals schon beim Wunsch oder beim Build. So sind "gemeldet" und "aktiv"
 * jederzeit konsistent; waehrend Priming/Fade gilt weiterhin die alte Latenz. */
int  pl_poly_swap_get_latency(const PL_PolySwap* s);
/* Aktive (aktivierte) FFT-Groesse bzw. Oversampling, fuer Diagnose/Test.
 * Wechselt erst mit der Aktivierung der neuen Engine (nach dem Priming). */
int  pl_poly_swap_active_fft(const PL_PolySwap* s);
int  pl_poly_swap_active_osamp(const PL_PolySwap* s);
int  pl_poly_swap_is_fading(const PL_PolySwap* s);

/* Diagnose des budgetierten Primings: Anzahl der im LETZTEN process()-Aufruf
 * tatsaechlich in die neue Engine geprimten Samples (<= maxBlock) und wie viele
 * Samples des aktuellen Priming-Bedarfs noch ausstehen (0 = Priming fertig). */
int  pl_poly_swap_last_prime_samples(const PL_PolySwap* s);
int  pl_poly_swap_prime_remaining(const PL_PolySwap* s);

/* Zustands-Getter (thread-sicher): Wunsch-Konfiguration und ob ein Wunsch noch
 * nicht erfuellt ist (desiredSeq != builtSeq). Fuer die spaetere UI-Anzeige. */
int  pl_poly_swap_desired_fft(const PL_PolySwap* s);
int  pl_poly_swap_desired_osamp(const PL_PolySwap* s);
int  pl_poly_swap_pending(const PL_PolySwap* s);

/* Test-/Diagnose-Hilfen (nur Message-Thread): erzwungene Build-Fehlschlaege und
 * Zaehler der tatsaechlich gestarteten Builds (Koalescing-Nachweis). */
void     pl_poly_swap_test_fail_builds(PL_PolySwap* s, int count);
unsigned pl_poly_swap_build_count(const PL_PolySwap* s);

/* Audio-Thread: Verarbeitung mit Crossfade beim anstehenden Swap. */
void pl_poly_swap_process(PL_PolySwap* s, const float* const* in,
                          float* const* out, int nCh, int nSamples);

/* Message-Thread: Re-Init nur als WUNSCH hinterlegen (thread-sicher, atomar:
 * desiredFft/desiredOsamp/desiredSeq++). Es wird NICHTS gebaut und NICHTS
 * anhand von s->fftSize entschieden. Mehrere Wuensche in kurzer Folge
 * koalescieren; der zuletzt gewuenschte Wert gewinnt. */
void pl_poly_swap_reconfigure(PL_PolySwap* s, int fftSize, int osamp);

/* Paket I.4: exakt zuletzt an die aktive Pitch-Engine gegebener Faktor der
 * Stimme v (inkl. Modulation), 0.0 fuer IDLE/PRIMING. Reine Telemetrie. */
float pl_poly_swap_voice_factor(const PL_PolySwap* s, int v);

/* WP-48b: waehlbarer Stimmen-Motor (0=Vocoder, 1=PSOLA). Der Wechsel ist ein
 * Reconfigure-Wunsch: die neue Engine wird gebaut, geprimt, dann klickfrei
 * getauscht; die gemeldete Latenz (pl_poly_swap_get_latency) folgt der
 * AKTIVEN Engine. Thread-sicher (jeder Thread, kein Lock). */
void pl_poly_swap_set_motor(PL_PolySwap* s, int motor);
int  pl_poly_swap_get_motor(const PL_PolySwap* s);          /* aktiv */
int  pl_poly_swap_desired_motor(const PL_PolySwap* s);      /* Wunsch */

/* Dritter Motor: Fensterobergrenze in ms. Aenderung ist ein Reconfigure-
 * Wunsch (FFT/Latenz folgen). Thread-sicher, allokationsfrei. */
void pl_poly_swap_set_psync_window_ms(PL_PolySwap* s, int windowMs);

/* WP-96 Teil A: Detector Sync (Ziel-Latenz-Lookahead, 0..80 ms).
 * Aenderung der Latenz -> NICHT automatisierbar; sie laeuft als Reconfigure-
 * Wunsch (desiredSeq++), die neue Engine wird geprimt und 15 ms klickfrei
 * getauscht. Gemeldet wird die Latenz erst nach der Aktivierung. */
void  pl_poly_swap_set_detector_sync_ms(PL_PolySwap* s, float syncMs);
float pl_poly_swap_get_detector_sync_ms(const PL_PolySwap* s);

/* WP-96b: Betriebsart (OFF/AUTO/MANUAL), automatisches Ziel und die
 * modusabhaengige Freigabe. Alle drei spiegeln nur; ein Rebuild wird
 * ausschliesslich dann angefordert, wenn sich die wirksame Ziel-Latenz
 * aendern kann (Mode-Wechsel, Auto-Ziel im AUTO-Modus, Freigabe-Wechsel
 * ausserhalb von OFF, Manual-Regler nur im MANUAL-Modus). */
void  pl_poly_swap_set_detector_sync_mode(PL_PolySwap* s, int mode);
int   pl_poly_swap_get_detector_sync_mode(const PL_PolySwap* s);
void  pl_poly_swap_set_detector_sync_auto_ms(PL_PolySwap* s, float autoMs);
float pl_poly_swap_get_detector_sync_auto_ms(const PL_PolySwap* s);
void  pl_poly_swap_set_sync_active_for_mode(PL_PolySwap* s, int active);
int   pl_poly_swap_get_sync_active_for_mode(const PL_PolySwap* s);

/* WP-96 Teil B: Wet Attack Swell (0..60 ms, 0 Samples Extra-Latenz) und der
 * blockweise Detektor-Modus. Beide sind live-atomare Spiegel (kein Rebuild,
 * keine Latenzaenderung); neu gebaute Engines erben sie. */
void  pl_poly_swap_set_wet_attack_swell_ms(PL_PolySwap* s, float swellMs);
float pl_poly_swap_get_wet_attack_swell_ms(const PL_PolySwap* s);
void  pl_poly_swap_set_detector_driven(PL_PolySwap* s, int driven);

/* Paket F.1c: Multi-Res Short-FFT-Wahl (0=Auto, 1=512, 2=1024, 3=2048; triggert
 * Reconfigure-Rebuild nur bei aktivem/gewuenschtem Motor Multi-Res FFT) und
 * Split-Frequenz in Hz (400..4000, live ohne Rebuild). */
void  pl_poly_swap_set_multires_short_fft(PL_PolySwap* s, int shortChoice);
int   pl_poly_swap_get_multires_short_fft(const PL_PolySwap* s);
void  pl_poly_swap_set_multires_split_hz(PL_PolySwap* s, float splitHz);
float pl_poly_swap_get_multires_split_hz(const PL_PolySwap* s);

/* Paket G/H: Beatbox-/Gesangs-Trennung vor den Stimmen.
 *   0        = Aus (Default, 0 ms Extra-Latenz)
 *   1        = Nativ (reiner C11-DSP-Fallback)
 *   2..1+M   = Beatbox-NN-Modell (Index = mode - 2)
 * Ein Wechsel zwischen Aus und An (>0) ist ein struktureller Rebuild
 * (Latenz 0 <-> +1024). Nativ <-> NN-Modelle laufen live ohne Rebuild. */
void pl_poly_swap_set_beatbox_bypass(PL_PolySwap* s, int mode);
int  pl_poly_swap_get_beatbox_bypass(const PL_PolySwap* s);

/* Message-Thread (regelmaessig, z. B. Timer): ausgemusterte Instanz freigeben
 * und den Wunsch-Zustand bis "Soll == Ist" abarbeiten (Loop-Build, hoechstens
 * ein Build pro Service; bei Fehlschlag bleibt der Wunsch fuer den naechsten
 * Versuch bestehen). Setzt Latenz/aktive FFT erst nach erfolgreichem Build. */
void pl_poly_swap_collect_garbage(PL_PolySwap* s);

/* UI/Diagnose (nur lesend). */
int   pl_poly_swap_active_voices(const PL_PolySwap* s);
int   pl_poly_swap_voice_note(const PL_PolySwap* s, int v);
int   pl_poly_swap_voice_state(const PL_PolySwap* s, int v);
float pl_poly_swap_voice_smoothed_factor(const PL_PolySwap* s, int v);
float pl_poly_swap_last_wet_rms(const PL_PolySwap* s);

/* WP-DPF-UI: additive X-Ray-Telemetrie der AKTIVEN Engine (nur Lesen). */
float pl_poly_swap_bb_harm_rms(const PL_PolySwap* s);
float pl_poly_swap_bb_perc_rms(const PL_PolySwap* s);
float pl_poly_swap_agc_gain(const PL_PolySwap* s);
float pl_poly_swap_tb_env_peak(const PL_PolySwap* s);
float pl_poly_swap_voice_burst_gain(const PL_PolySwap* s, int voice);

/* WP-75 (Diagnose/UI): Formant-Daten der AKTIVEN Engine (Quell-k, NN-k,
 * wirksamer Faktor). Nur lesend, allokationsfrei. */
int   pl_poly_swap_get_formant_diag(const PL_PolySwap* s, float* srcK,
                                    float* nnK, int maxK, float* factorOut);
int   pl_poly_swap_get_formant_src_diag(const PL_PolySwap* s, float* srcK,
                                        int maxK, float* factorOut,
                                        long long* timeOut, int* activeOut);
int   pl_poly_swap_compute_formant_nn_diag(const PL_PolySwap* s,
                                           const float* srcK, int nSrcK,
                                           float factor, long long lpcTime,
                                           int lpcActive, float* nnK,
                                           int maxNnK);

/* Stimmen-Laufzaehler der AKTIVEN Engine (allokationsfrei, atomar). */
void  pl_poly_swap_get_counters(const PL_PolySwap* s,
                                PL_PolyVoiceCounters* out);

#ifdef __cplusplus
}
#endif

#endif /* PL_POLY_SWAP_H_INCLUDED */
