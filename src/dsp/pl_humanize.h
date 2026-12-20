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

#define PL_HUMANIZE_MAX_VOICES   ( 16 )
#define PL_HUMANIZE_MAX_DELAY_MS ( 35.0f )

typedef struct {
    float amount;           /* 0..1   (Master; 0 = bit-identischer Bypass) */
    float timingMs;         /* 0..30  ms maximaler Stimmen-Versatz         */
    float detuneCents;      /* 0..30  ct organischer Drift/Detune           */
    float scoop;            /* 0..1   Tiefe des Onset-Scoops               */
    float dynamics;         /* 0..1   dezente Pegelvariation je Stimme      */
    float formantSpreadPct; /* 0..50  % Pro-Stimme-Formantspreizung (WP-98) */
    /* WP-99c: universeller Attack-Retrigger. 0 = Off (bit-identischer
     * Bypass); 5..200 ms verlangen eine mindestens so lange stimmlose Pause,
     * bevor der naechste stimmhafte Einsatz erneut ausloest. */
    float retriggerMs;      /* 0..200 ms (0 = Off)                         */
    /* WP-110b: Voice Character (0..100 %) im Humanizer. Wird mit `amount`
     * verkoppelt (effChar = amount * voiceCharacterPct/100) und liefert die
     * per-Stimme-deterministischen Residual-Koordinaten fuer pl_voice_char. */
    float voiceCharacterPct;
} PL_HumanizeParams;

/* WP-110b: Geglaettete Pro-Stimme-Charakterwerte fuer den Residual-Shaper.
 * Alle drei Werte sind bereits mit effChar skaliert und exakt 0 bei Bypass. */
typedef struct {
    float tiltNorm;   /* [-1, +1] * effChar (0.0 at bypass) */
    float breathAmt;  /* [ 0, +1] * effChar (0.0 at bypass) */
    float gritAmt;    /* [ 0, +1] * effChar (0.0 at bypass) */
} PL_HumanizeChar;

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
 * Bypass-Zustand zurueckgesetzt; laufende Stimmen blenden klickfrei aus. */
void pl_humanize_tick_frame(PL_Humanize* h, int nSamples, uint16_t activeMask);

/* 1, solange mindestens eine Stimme noch im Humanize-Pfad steht (inklusive
 * laufender 25-ms-Ausblendung nach amount = 0). Sonst 0. */
int  pl_humanize_has_active_voice(const PL_Humanize* h);

/* Pitch-Abweichung in Halbtoenen (0.0 bei Bypass). */
float pl_humanize_voice_semis(const PL_Humanize* h, int voice);
/* Pegel-Gain (1.0 bei Bypass). */
float pl_humanize_voice_gain(const PL_Humanize* h, int voice);

/* WP-98: Multiplikativer Formant-Faktor je Stimme (1.0 bei Bypass oder
 * Spread = 0). Alle Stimmen 0..15 werden gleich behandelt (kein Anker). */
float pl_humanize_voice_formant_scale(const PL_Humanize* h, int voice);

/* WP-110b: Geglaettete Pro-Stimme-Charakterwerte (exakt 0 bei Bypass
 * oder voiceCharacterPct <= 0). Audio-Thread, allokationsfrei. */
void pl_humanize_voice_char(const PL_Humanize* h, int voice,
                            PL_HumanizeChar* out);

/* WP-110b: Deterministische 16-Slot-Basis-Tilt-Norm [-1..+1] (Mittelwert 0
 * fuer N = 2, 4, 8, 16) fuer die UI-Analyzer-Vorschau (0 % Audio-CPU). */
float pl_humanize_char_base_tilt_norm(int slot);

/* Mikro-Timing auf ein Sample anwenden (Audio-Thread, allokationsfrei).
 * Bei Bypass wird raw unveraendert zurueckgegeben. */
float pl_humanize_process_sample(PL_Humanize* h, int voice, float raw);

/* Live-Telemetrie je Stimme (0..15). Arrays muessen
 * PL_HUMANIZE_MAX_VOICES Eintraege fassen; jeder der vier Zeiger darf NULL
 * sein (WP-98: dritter Zeiger = Formant-Versatz in %; WP-99d: vierter Zeiger
 * = Voice-Dynamics-Gain, exakt 1.0 bei Bypass). */
void pl_humanize_get_telemetry(const PL_Humanize* h, float* outCents,
                               float* outDelayMs, float* outFormantPct,
                               float* outGain);

#ifdef __cplusplus
}
#endif

#endif /* PL_HUMANIZE_H_INCLUDED */
