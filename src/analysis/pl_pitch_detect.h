/*
 * PitchLab - Pitch Detection (Meilenstein P3)
 *
 * Reiner Analyse-Parallelpfad: YIN/CMNDF auf 12-kHz-dezimiertem Signal.
 * Diese Datei ist absichtlich in C gehalten (die uebrige DSP-Ebene ist C)
 * und haengt NICHT von JUCE oder SAF ab. Es wird im Audio-Pfad weder
 * allokiert noch geloggt; alle Puffer werden in pl_pitch_detect_prepare()
 * vorallokiert.
 *
 * Verfahren (Spezifikation Abschnitt E):
 *   - Anti-Alias-FIR (64 Taps, Cutoff 5 kHz), Dezimation auf ~12 kHz
 *   - Zweipfad-Detektion auf demselben Signal:
 *       kurzer Pfad N' = 512 (42,7 ms @12 kHz), Skip 64 (5,3 ms), 55..1200 Hz;
 *       langer Pfad N' = 1024 (85,3 ms @12 kHz), 25..1200 Hz, nur ausgewertet
 *       wenn kurz unvoiced ist oder f0 < 100 Hz liefert.
 *   - CMNDF-Schwelle 0,15, Konfidenz = 1 - d'(tau0), Gate 0,7
 *   - Median-5 auf log2(f0) + 1-Pol-Glaettung (tau = 25 ms, bei grossen
 *     Spruengen adaptiv schneller), Oktav-Kontinuitaetspruefung
 *   - Bend-Pfad: 1-Pol (tau = 15 ms) auf dem ungeglaetteten f0
 *
 * Der kurze Pfad bleibt fuer Reaktion und f0 > 100 Hz massgeblich; der lange
 * Pfad ergaenzt tiefe Toene (bis 25 Hz), ohne die Reaktionszeit zu erhoehen.
 */

#ifndef PL_PITCH_DETECT_H_INCLUDED
#define PL_PITCH_DETECT_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Ergebnis einer Analyse. */
typedef struct {
    float f0;          /* geglaettete f0 in Hz (0 = unvoiced) */
    float f0Fast;      /* schnell geglaettete f0 (Bend-Pfad), Hz, 0 = unvoiced */
    float confidence;  /* 0..1 = 1 - d'(tau0) */
    float rms;         /* RMS des Analysefensters (VAD) */
    int   voiced;      /* 1 = validierte Tonhoehe, 0 = unvoiced */
    int   midiNote;    /* 0..127 oder -1 (unvoiced/VAD) */
    float cents;       /* -50..+50 relativ zur naechsten Note */
    int   onset;       /* 1 = neuer Attack oder Legato-Pluck-Onset auf diesem Frame */
} PL_PitchResult;

typedef struct PL_PitchDetector PL_PitchDetector;

/* Lifecycle (Allokation nur hier / in prepare). */
PL_PitchDetector* pl_pitch_detect_create(void);
void pl_pitch_detect_destroy(PL_PitchDetector** d);

/* Konfiguration + Vorallokation. Aufruf NICHT im Audio-Thread. */
void pl_pitch_detect_prepare(PL_PitchDetector* d, double sampleRate);
void pl_pitch_detect_reset(PL_PitchDetector* d);

/* Parameter (nicht automatisierbar). Jederzeit thread-safe. */
void pl_pitch_detect_setA4(PL_PitchDetector* d, float a4Hz);
void pl_pitch_detect_setConfidenceGate(PL_PitchDetector* d, float gate);   /* 0..1 */
void pl_pitch_detect_setThreshold(PL_PitchDetector* d, float threshold);   /* CMNDF */
/* WP-95: Beide RMS-Gate-Setter sind thread-safe (atomar). `setRmsGateDb`
 * bildet gateDb <= -66.0 dBFS auf exakt das historische lineare Gate
 * 0.0005f ab, damit der Default bit-identisch bleibt; sonst gilt
 * powf(10, gateDb/20). */
void pl_pitch_detect_setRmsGate(PL_PitchDetector* d, float rmsGate);       /* linear */
void pl_pitch_detect_setRmsGateDb(PL_PitchDetector* d, float gateDb);      /* dBFS */

/* WP-95: Quell-spezifisches Erkennungsprofil (Oktav-/Transientenregeln). */
#define PL_DETECT_PROFILE_VOCAL ( 0 ) /* Default: Vocal-Fry-Immunitaet & Melisma */
#define PL_DETECT_PROFILE_BASS  ( 1 ) /* E-Bass / gezupfte tiefe Instrumente */
void pl_pitch_detect_setProfile(PL_PitchDetector* d, int profile);
int  pl_pitch_detect_getProfile(const PL_PitchDetector* d);

/* WP-97 Option A: umschaltbares Tonhoehen-Erkennungsverfahren (lock-freie
 * Atomik). YIN ist der Legacy-Pfad (vorwaerts verankert, bit-identisch),
 * YIN Fast ist rueckwaerts verankert (neueste W Samples), MPM nutzt die
 * Type-II-NSDF mit nur einer Real-FFT pro Fenster. */
#define PL_DETECT_ALGO_YIN      ( 0 ) /* Default: Legacy-YIN/CMNDF (bit-identisch) */
#define PL_DETECT_ALGO_YIN_FAST ( 1 ) /* Rueckwaerts verankertes YIN/CMNDF */
#define PL_DETECT_ALGO_MPM      ( 2 ) /* McLeod Pitch Method (Type-II NSDF, 1 FFT) */
void pl_pitch_detect_setDetector(PL_PitchDetector* d, int detector);
int  pl_pitch_detect_getDetector(const PL_PitchDetector* d);

/* WP-97 (erweitert WP-96b): Nominaler Sync-Zielwert in ms, abgeleitet aus
 * der nicht automatisierbaren Detektor-Geometrie (Verfahren + Profil +
 * Pitch Min). Rein deterministisch, ohne Allokation. */
float pl_pitch_detect_nominal_sync_ms(int detector, int profile, float minHz);

/* WP-62-Rest: Suchbereich der Tonhoehenerkennung in Hz.
 *
 * Die beiden Grenzen sichern sich gegenseitig ab: setMinHz hebt eine zu
 * grosse Untergrenze auf (maxHz - 1 Hz) an, setMaxHz senkt eine zu kleine
 * Obergrenze ab (minHz + 1 Hz). Ein Kandidat ausserhalb [minHz, maxHz] gilt
 * als unvoiced (der letzte gueltige Wert wird gehalten); es wird NICHT auf
 * die Grenze geklemmt. Beide Setter thread-safe (atomar), Default 25/1200 Hz
 * (bisheriges Verhalten). */
void pl_pitch_detect_setMinHz(PL_PitchDetector* d, float minHz);
void pl_pitch_detect_setMaxHz(PL_PitchDetector* d, float maxHz);

/* WP-62-Rest: Zeitverhalten der F0-Nachfuehrung als Multiplikator der
 * Glaettungszeitkonstanten (Default 1.0 = bisheriges Verhalten; >1 traeger,
 * <1 flinker). Wird auf den 25-ms-Notenpfad und den 8-ms-Sprungpfad
 * angewendet. Thread-safe (atomar). */
void pl_pitch_detect_setResponsiveness(PL_PitchDetector* d, float factor);

/* Maximum per-hop records returned in a single host block (covers up to
 * 4096 samples @ 48 kHz = 16 hops at 256-sample decimated hop). */
#define PL_PITCH_DETECT_MAX_BLOCK_HOPS (16)

/* Processes nSamples mono samples and records up to maxHops completed
 * analysis hops in chronological order into outResults[0..nRecorded-1] and
 * outFramePos[0..nRecorded-1]. Returns the number of recorded hops
 * (0..maxHops). If totalProduced != NULL, writes the true total hop count
 * produced during this block. When more than maxHops occur in a single
 * block, the last slot holds the final hop with onset latched across all
 * overflowed hops so no attack trigger is ever lost. Zero allocations. */
int pl_pitch_detect_process_hops(PL_PitchDetector* d, const float* mono, int nSamples,
                                 PL_PitchResult* outResults, int* outFramePos, int maxHops,
                                 int* totalProduced);

/* Analyse. Verarbeitet nSamples Mono-Samples (Host-Rate). Gibt die Anzahl
 * der in diesem Block abgeschlossenen Analyseframes zurueck (0 = keiner).
 * Wenn mindestens ein Frame fertig wurde, ist *result gefuellt und *framePos
 * enthaelt den Host-Sample-Index des letzten Frames innerhalb des Blocks
 * [0..nSamples-1]; onset wird ueber alle Hops des Blocks gelatcht. Bei 0
 * bleiben result/framePos unveraendert. */
int pl_pitch_detect_process(PL_PitchDetector* d,
                            const float* mono,
                            int nSamples,
                            PL_PitchResult* result,
                            int* framePos);

/* Letztes Ergebnis (auch ohne neuen Frame lesbar). */
const PL_PitchResult* pl_pitch_detect_last(const PL_PitchDetector* d);

/* Hop-Dauer in Sekunden (= Hop / fs'), fuer die MIDI-Ratenbegrenzung. */
float pl_pitch_detect_get_hop_seconds(const PL_PitchDetector* d);

/* ---------------------------------------------------------------------- */
/* Diagnose-Zaehler des Analysepfads (allokationsfrei, atomar).            */
/* ---------------------------------------------------------------------- */
/* Zaehlt die abgeschlossenen Analyseframes und wie viele davon per         */
/* RMS-Kurzschluss vor der teuren Differenzfunktion als unvoiced verworfen  */
/* wurden. Invariante: framesTotal == framesSkippedSilence + framesExpensive */
/* (framesExpensive = Frames, fuer die pl_analyse_window() wirklich lief).   */
/* Der Kurzschluss ist verhaltensneutral: er greift nur, wenn Kurz- UND      */
/* Langfenster unter dem RMS-Gate liegen - dann sind beide Voiced-Bedingungen */
/* (rms >= Gate) ohnehin falsch.                                            */
typedef struct {
    unsigned long long framesTotal;
    unsigned long long framesSkippedSilence;
    unsigned long long framesExpensive;
} PL_PitchDetectStats;

/* Liest die Zaehler (jeder Thread). `out` wird immer geschrieben. */
void pl_pitch_detect_get_stats(const PL_PitchDetector* d, PL_PitchDetectStats* out);

/* Setzt die Zaehler auf 0 (jeder Thread, allokationsfrei). Wird auch von
 * pl_pitch_detect_reset()/prepare() ausgefuehrt. */
void pl_pitch_detect_reset_stats(PL_PitchDetector* d);

#ifdef __cplusplus
}
#endif

#endif /* PL_PITCH_DETECT_H_INCLUDED */
