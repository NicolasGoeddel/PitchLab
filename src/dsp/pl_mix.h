/*
 * PitchLab - pl_mix: host-neutrale Dry/Wet-Mischung (WP-24, S3)
 *
 * ZWECK
 *   Ein einziges, host-unabhaengiges C11-Modul, das kuenftig in ALLEN vier
 *   Modi (FREE, REFERENCE, MIDI_MONO, MIDI_POLY) dieselbe Mischung liefert:
 *
 *       out = dry * (1 - w) + wet * gate * w        mit w in [0,1]
 *
 *   - Das Dry-Signal ist latenzausgeglichen (gleich lange Verzoegerung wie der
 *     Wet-Pfad) und wird vom Wet-Gate NIE beeinflusst. Es kommt 1:1 auf beiden
 *     Kanaelen durch (ein gemeinsamer mono-Ring erzwingt identische Kanaele).
 *   - Nur der Wet-Anteil wird gegated (10 ms linearer Fade).
 *   - w (dryWet) wird mit einer 1-Pol-Glaettung (tau = 20 ms) gefahren, damit
 *     Parameter-Automatisierung nicht knackt.
 *   - Ein Peak-Limiter (instant attack, ~50 ms release, Ceiling -0.3 dBFS)
 *     schuetzt den Ausgang; zusaetzlich wird hart auf +/-1.0 geklemmt.
 *
 * THREADING-MODELL
 *   Message-Thread (darf allokieren, keine Echtzeit):
 *       pl_mix_create / pl_mix_destroy / pl_mix_prepare / pl_mix_set_latency
 *       / pl_mix_reset
 *   Audio-Thread (allokationsfrei, lockfrei, kein Log/IO):
 *       pl_mix_set_dry_wet (thread-safe, atomares Ziel),
 *       pl_mix_tick / pl_mix_push / pl_mix_mix_ch / pl_mix_process_block.
 *
 *   pl_mix_set_latency() stellt eine Anfrage; der Audio-Thread uebernimmt sie
 *   beim naechsten pl_mix_push() und blendet den Tap weich um. Ein Lock wird
 *   dafuer nicht benoetigt (atomare Felder).
 *
 * WARUM EIN MONO-RING
 *   Der Dry-Pfad ist in beiden Kanaelen physisch identisch. Ein einziger mono
 *   Ring garantiert damit ohne Zusatzlogik, dass L/R des Dry-Signals exakt
 *   gleich sind - unabhaengig davon, ob der Host in-place arbeitet.
 *
 * WARUM DRY NICHT GEGATED WIRD
 *   Das Gate dient dazu, im Wet-Pfad Stille zu erzeugen (z. B. wenn keine MIDI-
 *   Note gehalten wird). Das Original-Signal soll aber immer hoerbar bleiben.
 *   Deshalb multipliziert das Gate ausschliesslich den Wet-Anteil; der Dry-Anteil
 *   ist von gateOpen unabhaengig.
 *
 * Reines C11, keine JUCE/DPF/Host-Abhaengigkeit.
 */

#ifndef PL_MIX_H_INCLUDED
#define PL_MIX_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Physische Laenge des Dry-Rings: PL_LATENCY_FRAME (128) + groesste FFT
 * (16384). Damit passen alle heute moeglichen Latenzen (128 + fft) hinein. */
#define PL_MIX_MAX_LATENCY   16512   /* PL_LATENCY_FRAME + 16384 */

/* Zeitkonstante der Wet-Koeffizienten-Glaettung (1-Pol), 20 ms. */
#define PL_MIX_DW_TAU_MS     20.0f

/* Lineare Fade-Zeit des Wet-Gates (Oeffnen und Schliessen), 10 ms. */
#define PL_MIX_GATE_FADE_MS  10.0f

/* Limiter-Ceiling: -0.3 dBFS (Linearwert in prepare(): ~0.96605). */
#define PL_MIX_LIMIT_DB      (-0.3f)

/* Peak-Hold-Zeit des Limiters vor dem 50-ms-Release (5 ms deckt Halbwellen
 * bis ~100 Hz ab und verhindert tieffrequentes Halbwellen-Clipping). */
#define PL_MIX_LIMIT_HOLD_MS  5.0f

/* WP-92: Choir Tone auf dem Wet-Bus. Zwei RBJ-Shelves 2. Ordnung
 * (S = 1, Butterworth-Flanke) formen NUR das Wet-Signal, bevor es in die
 * Dry/Wet-Mischung geht. Damit bleibt der Dry-Pfad unberuehrt und es entsteht
 * keine zusaetzliche Latenz. Die Eckfrequenzen sind fest. */
#define PL_MIX_CHOIR_BASS_HZ  (150.0f)
#define PL_MIX_CHOIR_AIR_HZ   (3500.0f)
#define PL_MIX_CHOIR_MIN_DB   (-12.0f)
#define PL_MIX_CHOIR_MAX_DB   (12.0f)

/* Opaker Zustand. */
typedef struct PL_Mix PL_Mix;

/* Erzeugt den Zustand und allokiert den Dry-Ring.
 * Rueckgabe: Handle oder NULL bei Allokationsfehler. Message-Thread. */
PL_Mix* pl_mix_create(void);

/* Gibt Ring und Zustand frei und setzt *m auf NULL. Message-Thread. */
void    pl_mix_destroy(PL_Mix** m);

/* Konfiguriert Abtastrate, Kanalzahl, Blockgroesse und Startlatenz.
 * Setzt die Koeffizienten (Glaettung, Gate-Fade, Limiter) und ruft reset().
 * Allokiert nur, falls create() zuvor keinen Ring belegen konnte.
 * Message-Thread. */
void    pl_mix_prepare(PL_Mix* m, double sampleRate, int nChannels,
                       int maxBlock, int latencySamples);

/* Verschiebt den Dry-Tap ohne Realloc. Der Wechsel wird mit einem
 * 15-ms-smoothstep zwischen alter und neuer Tap-Position geblendet, damit ein
 * FFT-/Latenzwechsel nicht knackt. Die Ring-Inhalte bleiben gueltig.
 * Thread-safe (Anfrage an den Audio-Thread). */
void    pl_mix_set_latency(PL_Mix* m, int latencySamples);

/* Setzt den Dry/Wet-Zielwert (0 = nur Dry, 1 = nur Wet), thread-safe. Die
 * tatsaechliche Anwendung erfolgt geglaettet in pl_mix_tick(). */
void    pl_mix_set_dry_wet(PL_Mix* m, float wet01);

/* Setzt alle Zustaende zurueck (Ring, Glaettung, Gate offen, Limiter). Die
 * Wet-Glaettung springt dabei auf das aktuelle Ziel (Snap). */
void    pl_mix_reset(PL_Mix* m);

/* Pro Sample: aktualisiert Wet-Koeffizient und Wet-Gate. `gateOpen` != 0
 * oeffnet das Gate (Wet hoerbar), 0 schliesst es (Wet-Fade). Dry unberuehrt. */
void    pl_mix_tick(PL_Mix* m, int gateOpen);

/* WP-92: Choir Tone (Wet-Bus-Shelves). Die Setter sind thread-safe (atomares
 * Ziel, Bereich auf -12..+12 dB geklemmt); die Glaettung (~15 ms, 1-Pol)
 * laeuft im Audio-Pfad in pl_mix_tick(). Bei 0 dB ist der Filter exakt
 * umgangen (keine Filter-Arithmetik, Zustand bleibt null, bit-identisch). */
void    pl_mix_set_choir_bass_db(PL_Mix* m, float db);
float   pl_mix_get_choir_bass_db(const PL_Mix* m);
void    pl_mix_set_choir_air_db(PL_Mix* m, float db);
float   pl_mix_get_choir_air_db(const PL_Mix* m);

/* Pro Sample: schiebt das Rohsignal (mono) in den Dry-Ring und berechnet den
 * aktuell gueltigen (ggf. geblendeten) Dry-Tap fuer die Kanal-Mischung. */
void    pl_mix_push(PL_Mix* m, float dryMono);

/* Pro Sample/Kanal: mischt Dry (aus dem Tap) und Wet, wendet Gate-Gewichtung
 * und Limiter an. `wet` ist der rohe Wet-Wert des Kanals. */
float   pl_mix_mix_ch(PL_Mix* m, int ch, float wet);

/* Pro Sample (Stereo-verlinkt): mischt Dry und Wet fuer 1..2 Kanaele mit
 * gemeinsamem Peak-Limiter-Gain (gNeed = min(gNeedL, gNeedR)) und
 * PL_MIX_LIMIT_HOLD_MS Peak-Hold. `wetIn` und `outSample` duerfen
 * identisch sein. */
void    pl_mix_mix_frame(PL_Mix* m, const float* wetIn, float* outSample,
                         int nCh);

/* Bequeme Blockverarbeitung. `io` enthaelt auf dem Weg hinein das Wet-Signal
 * je Kanal und auf dem Weg hinaus die Mischung. `dryMono` ist das Rohsignal
 * (darf `io[0]` sein -> In-Place). `gateOpen` wie in pl_mix_tick(). */
void    pl_mix_process_block(PL_Mix* m, const float* dryMono,
                             float* const* io, int nCh, int n, int gateOpen);

/* WP-34: Diagnose des zuletzt berechneten Dry-Anteils (nach Tap und
 * Grenz-Saeuberung). Immer finit, solange die Saeuberung aktiv ist. */
float   pl_mix_last_dry(const PL_Mix* m);

/* WP-46: aktueller Wet-Gate-Gain 0..1 (1 = offen, 0 = geschlossen). Dient als
 * reine Diagnose/Abfrage (z. B. Nachweis, dass ein von aussen erzwungenes Gate
 * auch ohne klingende Note offen bleibt) und benutzt dieselbe 10-ms-Blende wie
 * der Noten-Zustand (PL_MIX_GATE_FADE_MS). Kein Zustand wird veraendert. */
float   pl_mix_gate_gain(const PL_Mix* m);

/* Gate-Ziel je Quellmodus:
 *   FREE            -> 1 (immer offen)
 *   REFERENCE       -> voiced
 *   MIDI_MONO/POLY  -> noteHeld
 * Die Quell-Konstanten stammen aus pl_midi_types.h (PL_SRC_*). */
int     pl_mix_gate_target(int pitchSource, int voiced, int noteHeld);

#ifdef __cplusplus
}
#endif

#endif /* PL_MIX_H_INCLUDED */
