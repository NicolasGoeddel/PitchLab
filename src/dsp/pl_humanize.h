/*
 * PitchLab - Voice-Humanizing (WP-82).
 *
 * Reines C11, ohne Host-/JUCE-/DPF-Abhaengigkeit.
 *
 * Pro Stimme:
 *  - vorallokierte Mono-Delay-Line (max. 35 ms, Puffer nur in prepare()),
 *  - klickfreier Dual-Tap-Crossfade (25 ms) bei Noten-/Akkord-Onsets,
 *  - deterministischer PRNG (identische Laeufe sind bit-identisch),
 *  - statischer Onset-Intonationsversatz + zweistufiger langsamer 1/f-Drift,
 *  - 2nd-Order-Onset-Scoop mit kleinem Ueberschwinger,
 *  - dezente Pegelvariation je Stimme.
 *
 * Der Audio-Pfad allokiert nicht, sperrt nicht, loggt nicht. Bei
 * amount <= 1e-6 liefern alle Funktionen exakt den Bypass-Zustand
 * (0 ct, Gain 1.0, process_sample == raw) -> bit-identisch.
 */
#ifndef PL_HUMANIZE_H_INCLUDED
#define PL_HUMANIZE_H_INCLUDED

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PL_HUMANIZE_MAX_VOICES   ( 8 )
#define PL_HUMANIZE_MAX_DELAY_MS ( 35.0f )

typedef struct {
    float amount;       /* 0..1   (Master; 0 = bit-identischer Bypass) */
    float timingMs;     /* 0..30  ms maximaler Stimmen-Versatz         */
    float detuneCents;  /* 0..30  ct organischer Drift/Detune           */
    float scoop;        /* 0..1   Tiefe des Onset-Scoops               */
    float dynamics;     /* 0..1   dezente Pegelvariation je Stimme      */
} PL_HumanizeParams;

typedef struct PL_HumanizeVoice PL_HumanizeVoice;
typedef struct PL_Humanize PL_Humanize;

/* Control-Thread (Allokation nur hier). */
PL_Humanize* pl_humanize_create(void);
void         pl_humanize_destroy(PL_Humanize** h);

/* Mono-Delay-Puffer vorallokieren (Message-/Prepare-Thread). */
int  pl_humanize_prepare(PL_Humanize* h, double sampleRate);
void pl_humanize_reset(PL_Humanize* h);

/* Parameter-Spiegel (jeder Thread, allokationsfrei). */
void pl_humanize_set_params(PL_Humanize* h, const PL_HumanizeParams* p);

/* Neuer Onset einer Stimme (Audio-Thread): zieht statisches Detune,
 * Scoop und Pegelziel neu; der Delay wechselt per 25-ms-Crossfade. */
void pl_humanize_trigger_voice(PL_Humanize* h, int voice);

/* Ein Frame/Block fuer die aktiven Stimmen fortschreiben. `activeMask`
 * ist Bit v = Stimme v klingt. Bei amount <= 1e-6 wird sauber auf den
 * Bypass-Zustand zurueckgesetzt. */
void pl_humanize_tick_frame(PL_Humanize* h, int nSamples, uint8_t activeMask);

/* Pitch-Abweichung in Halbtoenen (0.0 bei Bypass). */
float pl_humanize_voice_semis(const PL_Humanize* h, int voice);
/* Pegel-Gain (1.0 bei Bypass). */
float pl_humanize_voice_gain(const PL_Humanize* h, int voice);

/* Mikro-Timing auf ein Sample anwenden (Audio-Thread, allokationsfrei).
 * Bei Bypass wird raw unveraendert zurueckgegeben. */
float pl_humanize_process_sample(PL_Humanize* h, int voice, float raw);

/* Live-Telemetrie je Stimme (0..7). Arrays muessen 8 Eintraege fassen. */
void pl_humanize_get_telemetry(const PL_Humanize* h, float* outCents8,
                               float* outDelayMs8);

#ifdef __cplusplus
}
#endif

#endif /* PL_HUMANIZE_H_INCLUDED */
