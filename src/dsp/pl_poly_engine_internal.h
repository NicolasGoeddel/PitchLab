/*
 * PitchLab - Poly-Engine internal shared header (WP-121 Stage 2).
 *
 * Included exclusively by src/dsp/pl_poly_engine*.c. Not part of the public API.
 */

#ifndef PL_POLY_ENGINE_INTERNAL_H_INCLUDED
#define PL_POLY_ENGINE_INTERNAL_H_INCLUDED

#include "pl_poly_engine.h"
#include "sparta_pitch_shift.h"
#include "pl_latency.h"
#include "pl_mix.h"
#include "pl_psync.h"
#include "pl_wsola.h"
#include "pl_multires.h"
#include "pl_transient_bypass.h"
#include "pl_beatbox_sep.h"
#include "pl_lpc.h"
#include "pl_voice_char.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>


/* Mindestgroesse des Beatbox-Percussion-Rings; die tatsaechliche Groesse
 * wird in prepare() dynamisch aus Motorlatenz + Lookahead bestimmt. */
#define PL_BB_PERC_RING_MIN  ( 32768 )
/* WP-111: fester Delay-Ring fuer den optionalen LPC-Lookahead. */
#define PL_POLY_LPC_LOOK_RING ( 4096 )
#define PL_POLY_LPC_LOOK_MASK ( PL_POLY_LPC_LOOK_RING - 1 )

/* Klasse-2-Atomik (WP-32a): Parameter, die vom Control-Thread gesetzt und im
 * Audio-Thread gelesen werden. Relaxed genuegt. Das Mischmodus-Feld wird im
 * Sample-Loop weiterhin an Ort und Stelle gelesen (kein Block-Snapshot). */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_ATOMIC_INT            _Atomic int
# define PL_ATOMIC_FLOAT          _Atomic float
# define PL_ATOMIC_ULL            _Atomic unsigned long long
# define PL_ATOMIC_LOAD_RLX(p)    atomic_load_explicit((p), memory_order_relaxed)
# define PL_ATOMIC_STORE_RLX(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
# define PL_ATOMIC_ADD_RLX(p, v)  atomic_fetch_add_explicit((p), (v), memory_order_relaxed)
#else
# define PL_ATOMIC_INT            int
# define PL_ATOMIC_FLOAT          float
# define PL_ATOMIC_ULL            unsigned long long
# define PL_ATOMIC_LOAD_RLX(p)    (*(p))
# define PL_ATOMIC_STORE_RLX(p, v) (*(p) = (v))
# define PL_ATOMIC_ADD_RLX(p, v)  ((*(p)) += (v))
#endif

#define PL_POLY_DENORMAL_EPS ( 1.0e-20f )

/* Oktav-/Ausreisser-Schutz der Detection (identisch zum FactorResolver). */
#define PL_POLY_OCTAVE_JUMP_SEMIS   ( 11.0f )
#define PL_POLY_JUMP_CONFIRM_FRAMES ( 2 )

/* Nach so vielen aufeinanderfolgenden "unvoiced"-Frames gilt eine echte Pause:
 * die gemerkte Tonhoehe (heldDetF0) verfaellt, damit der naechste Attack NICHT
 * gegen eine veraltete Vor-Pausen-Tonhoehe geprueft wird (sonst blieb bei einem
 * Oktavsprung der alte Pitch-Faktor fuer ~3 Frames stehen = hoerbarer Bug).
 * Innerhalb von laufendem Gesang (kein unvoiced) bleibt der Schutz aktiv.
 * Option O2: 2 Detektor-Frames = 10.7 ms (5.33 ms/Frame), unabhaengig von der
 * Host-Blockgroesse (Aufruf nur je echtem Detektor-Frame). */
#define PL_POLY_UNVOICED_RESET_FRAMES ( 2 )

/* Fix (WP-48): Laenge der Umschaltblende zwischen Direktpfad und LPC-/Formant-
 * Ausgang. 15 ms: kurz genug, um nicht als langes Ueberblenden zweier Klaenge
 * hoerbar zu sein, lang genug, dass der sonst hoerbare Sprung (Klick, Burst)
 * verschwindet. Beide Quellen liegen mit derselben PSOLA-Latenz an. */
#define PL_POLY_FORMANT_BLEND_MS ( 20.0 )

/* WP-112: WSOLA-Unison-Phasen-Resync. 15 Frames * 128 / 48000 = 40 ms
 * Beruhigungszeit, damit kurze Vibrato-/Drift-Nulldurchgaenge nie
 * faelschlich ausloesen; Crossfade 512 Samples = 10.7 ms @ 48 kHz. */
#define PL_POLY_WSOLA_RESYNC_MATCH_FRAMES ( 15 )
#define PL_POLY_WSOLA_RESYNC_SAMPLES      ( 512 )

/* Fix (WP-48/WP-72): Vorlauf des Forward-Filters vor dem Einblenden. Die Kette
 * (De-Emphasis + 75-Hz-Hochpass + Praediktor) hat beim Kaltstart eine
 * niederfrequente Einschwing-Transiente (Integrator-/Hochpass-Zustand bei 0).
 * Wird sie direkt eingeblendet, hoert man einen Pegel-Burst. Deshalb laeuft
 * sie bei Ausgabe-Gewicht 0 (Ausgabe bleibt Direktpfad), bis die Zustands-
 * speicher eingeschwungen sind - erst dann beginnt die Blende.
 *
 * Fix 2 (WP-72) macht die LPC-Analyse nur noch bei PRESERVE an. Damit ist die
 * Kette beim Umschalten von "aus" auf "bewahren" KALT: das Analysefenster ist
 * leer und die Pegel-Nachfuehrung in pl_lpc (rmsIn/rmsOut/gainCur) startet
 * kalt. Der Vorlauf muss daher nur die Einschwingzeit der Filter und das
 * Fuellen des Analysefensters (2048 Samples = 42,7 ms) abdecken - dafuer
 * reichen 200 ms. Den frueheren Grund fuer 600 ms (die kalte
 * Pegel-Nachfuehrung mit 100-ms-Zeitkonstante) beseitigt Fix 1c: waehrend des
 * Vorlaufs wird der laufende Direktpfad-Pegel gemessen (EMA) und am Ende
 * einmalig als Referenz uebernommen. Die Blende startet damit pegelgleich.
 *
 * Messung an psola_formant_switch (IGNORE->PRESERVE, +7 HT, 110 Hz):
 *   Vorlauf 200 ms, ohne Pegel-Einmessung -> Loch -7,00 dB (FAIL)
 *   Vorlauf 200 ms, mit Pegel-Einmessung  -> Loch -3,40 dB (PASS, Grenze -5;
 *                                            Rest ist das Korn-Raster des
 *                                            Signals selbst, das auch im
 *                                            Direktpfad +-2 dB schwankt)
 *   Vorlauf 600 ms (zurueckgenommen)      -> Loch -1,97 dB */
#define PL_POLY_FORMANT_WARM_MS ( 200.0 )

/* WP-118: Unified chromatic hysteresis & pitch pull (identisch zu pl_harmony.c,
 * damit MIDI Mono/Poly, Scale und MIDI Chord dasselbe Ansprechverhalten haben). */
#define PL_POLY_SNAP_HYST_SEMIS  0.65  /* unified +-65 ct chromatic hysteresis */
#define PL_POLY_SNAP_STEP_MS    28.0f  /* unified 28 ms step confirmation */
#define PL_POLY_SNAP_PAUSE_MS   40.0f  /* unvoiced gap triggering fresh onset */

struct PL_PolyEngine {
    PL_VoicePool* pool;
    double sampleRate;
    int    nChannels;
    int    prepared;

    /* Engine-Konfiguration (FFT/Oversampling) der Stimmen. Default 4096/4;
     * im Produktionsbetrieb fest, fuer Tests/Re-Init konfigurierbar. */
    int    fftSize;
    int    osamp;
    int    motor;   /* WP-48b/Paket D: 0=Vocoder, 1=PSOLA, 2=PSYNC, 3=WSOLA, 4=MULTIRES */
    int    psyncWindowMs; /* dritter Motor: Fensterobergrenze in ms */
    int    multiResShortFft;          /* Paket F.1c: 0=Auto, 1=512, 2=1024, 3=2048 */
    PL_ATOMIC_FLOAT multiResSplitHz;  /* Paket F.1c: Uebergangsfrequenz in Hz */
    PL_TransientBypass* tb;
    PL_ATOMIC_INT       tbEnabled;
    float  tbRaw[PL_POLY_FRAME_SIZE];
    float  tbEnv[PL_POLY_FRAME_SIZE];
    int    tbActive;
    /* WP-112: Multi-Voice-Pegelnachfuehrung fuer den Transienten-Bypass
     * (bei gsum <= 1.01f exakt 1.0 -> 100 % bit-identisch fuer 1-Stimmen-Tests). */
    float  tbDryRmsSq;
    float  tbWetRmsSq;
    float  tbGainCur;
    float  tbRmsCoef;   /* tau = 60 ms (per-sample) */
    float  tbGainCoef;  /* tau = 30 ms (per-sample) */
    int    tbRmsPrimed;

    /* Paket G: schaltbare Echtzeit-Beatbox-/Gesangs-Trennung vor den Stimmen. */
    int             beatboxBypass;
    PL_BeatboxSep*  bbSep;
    float*          bbPercRing;
    int             bbPercRingSize;  /* dynamisch, Zweierpotenz, >= MIN */
    int             bbPercRingMask;
    long long       bbPercWritePos;
    float           bbHarm[PL_POLY_FRAME_SIZE];
    float           bbPerc[PL_POLY_FRAME_SIZE];
    float           bbPercFrame[PL_POLY_FRAME_SIZE];

    /* WP-111: optionaler zentrierter LPC-Lookahead (+6,7 ms) auf den vier
     * LPC-Motoren; Delay-Ring nur bei lpcLookSamples > 0 allokiert. */
    int    formantLookahead;
    int    lpcLookSamples;
    float* lpcLookRing;
    int    lpcLookPos;
    float  lpcLookAudio[PL_POLY_FRAME_SIZE];

    /* WP-96 Teil A: Detector Sync (Ziel-Latenz-Lookahead). Vor prepare()
     * gesetzt; syncDelaySamples wird in prepare() aus Ziel und Motorlatenz
     * gecacht. Der Ring ist die einzige Allokation und liegt im Message-Thread. */
    float     detectorSyncMs;
    int       detectorSyncMode;      /* WP-96b: OFF / AUTO / MANUAL */
    float     detectorSyncAutoMs;    /* WP-96b: Ziel aus der Detektor-Geometrie */
    int       syncActiveForMode;     /* WP-96b: 0 in Free / Fixed Root */
    int       syncDelaySamples;
    float*    syncRing;
    int       syncRingLen;
    int       syncRingMask;
    long long syncWritePos;

    /* gemeinsamer Input-FIFO/Hop */
    float  inFIFO[PL_MAX_CHANNELS][PL_POLY_FRAME_SIZE];
    int    fifoIdx;
    /* WP-101b: Spitzenwert des zuletzt verarbeiteten 128-Sample-Frames
     * (ungeblendeter Eingang). Entscheidet, ob eine frisch gestartete Stimme
     * mitten im Live-Signal (-> 4-ms-Eingangsblende) oder aus der Stille
     * heraus (-> keine Blende noetig, Sprung 0) startet. */
    float  prevFramePeak;
    float  voiceFrame[PL_MAX_CHANNELS][PL_POLY_FRAME_SIZE]; /* Scratch pro Voice */
    /* WP-92 (Follow-up): pro Frame berechneter, bereits geglaetteter
     * Basis-Faktor je Stimme (Glide + Humanize/Vibrato). Die Motoren erhalten
     * diesen Wert direkt, damit weder Glide noch Modulation nachglaettet oder
     * gesnappt werden. */
    float  frameFactor[PL_MAX_VOICES];
    /* WP-112: WSOLA Unison Phase-Resync (nur aktiv wenn >=2 aktive Stimmen
     * denselben Pitch-Faktor >= 40 ms teilen und auseinander gedriftet sind).
     * Audit D6: Samples/Frames werden mit der Samplerate skaliert (bei
     * 48 kHz exakt 512 / 15). */
    int   wsolaResyncSamples;
    int   wsolaResyncMatchFrames;
    int   wsolaMatchFrames[PL_MAX_VOICES];   /* consecutive frames matching leader factor */
    int   wsolaResyncLeader[PL_MAX_VOICES];  /* leader voice index (-1 = idle) */
    int   wsolaResyncPos[PL_MAX_VOICES];     /* sample progress [0..resyncSamples] */
    float wsolaLeaderBuf[PL_MAX_VOICES][PL_POLY_FRAME_SIZE];
    int   wsolaLeaderValid[PL_MAX_VOICES];   /* 0 = none, 1 = LPC, 2 = direct */

    /* Parameter */
    PL_ATOMIC_INT   mixMode;
    PL_ATOMIC_FLOAT dryWet;          /* 0..1 (1 = 100% wet) */
    PL_ATOMIC_FLOAT spread;          /* pro Block in refresh_pans gelesen */
    /* WP-81d: Chor-Panning (Scale / MIDI Chord). Nur der Audio-Thread
     * schreibt/liest diese Felder; 0 = pitch-basierte Verteilung wie bisher
     * (MIDI Poly und alle Audio-Goldens bleiben bit-identisch). */
    int   harmonyPanActive;
    float harmonyPan[PL_MAX_VOICES];
    /* WP-100: Unison-Spiegel. Control-Thread setzt, Audio-Thread liest.
     * unisonMonoMode = 1, wenn MIDI Mono die Unison-Stimmen sofort starten soll. */
    PL_ATOMIC_INT unisonMode;
    PL_ATOMIC_INT unisonMonoMode;

    /* WP-82/WP-99c: Voice-Humanizing. Die Instanz allokiert nur in
     * create/prepare; der Audio-Thread liest die atomaren Param-Spiegel
     * einmal pro Block. */
    PL_Humanize* humanize;
    PL_ATOMIC_FLOAT humAmount;
    PL_ATOMIC_FLOAT humTimingMs;
    PL_ATOMIC_FLOAT humDetuneCents;
    PL_ATOMIC_FLOAT humScoop;
    PL_ATOMIC_FLOAT humDynamics;
    PL_ATOMIC_FLOAT humFormantSpreadPct;
    PL_ATOMIC_FLOAT humRetriggerMs;
    /* WP-110b: Voice Character laeuft ueber den Humanizer-Spiegel
     * (effChar = Humanize Amount * Voice Character). */
    PL_ATOMIC_FLOAT humVoiceCharPct;
    /* WP-99c: nur Audio-Thread; misst die stimmlose Pause fuer den
     * universellen Attack-Retrigger (0 ms = Off). */
    float humUnvoicedMs;
    int   humWasVoiced;
    /* Onset-Erkennung fuer den Harmonizer (nur Audio-Thread). */
    int   humPrevHarmonyNote[PL_MAX_VOICES];
    int   humPrevHarmonyActive[PL_MAX_VOICES];
    PL_ATOMIC_INT   refMode;
    /* WP-118: Unified Pitch Snap/Pull (MIDI Mono/Poly + Target Note). */
    PL_ATOMIC_FLOAT pitchSnapPct;   /* 0..100 %, default 100.0f */
    PL_ATOMIC_FLOAT pitchPullSec;   /* 0..4 s,   default 0.0f   */
    /* Block-Thread chromatic hysteresis & pull state (zero allocations). */
    int    snapRefMidi;      /* locked reference MIDI note (-1 = uninitialized) */
    int    snapRefInit;      /* 1 once snapRefMidi is valid */
    int    snapCandMidi;     /* candidate MIDI note for step debounce (-1 = none) */
    float  snapCandHoldMs;   /* elapsed candidate hold time (ms) */
    float  snapUnvoicedMs;   /* consecutive unvoiced time (ms) */
    int    snapOnsetPending; /* 1 after >= 40 ms unvoiced pause */
    double snapSlowDrift;    /* 1-pole EMA drift (semitones) for Pitch Pull */
    double snapKeptDev;      /* effective kept deviation applied in note_factor */
    float  a4;
    int    fixedReferenceNote; /* Fixed-Modus: Referenz-Note (Default 69) */
    float  detF0;
    /* WP-100b: detF0 des vorigen Blocks. Erkennt eine echte Live-Aenderung
     * der Detektor-Tonhoehe, damit `Target Note`/`Relative` den Faktor sofort
     * nachziehen (ohne Glide-Verzoegerung). */
    float  prevDetF0;
    int    detVoiced;
    int    detSeen;            /* 1, sobald set_detected_f0 mindestens einmal kam */
    float  heldDetF0;          /* zuletzt akzeptierte plausible f0 */
    int    heldDetValid;
    int    detOctPend;         /* Bestaetigungszaehler Oktavsprung */
    int    unvoicedRun;        /* aufeinanderfolgende unvoiced-Frames (Pause) */
    int    attackSnap;         /* 1 = naechster Block: Faktor sofort setzen */
    int    periodSnap;         /* 1 = naechster Block: PSOLA-Periode snappen */
    float  glideMs;
    /* WP-96 Teil B: Wet Attack Swell (nur Wet-Bus, 0 Samples Extra-Latenz).
     * Die beiden Parameter sind live-atomar; die Huellkurve laeuft rein im
     * Audio-Thread und ist bei 0 ms / nicht-detektorgetrieben exakter Bypass. */
    PL_ATOMIC_FLOAT wetAttackSwellMs;
    PL_ATOMIC_INT   detectorDriven;
    double swellPos;
    double swellInFast;
    double swellInSlow;
    double swellFastCoef;
    double swellSlowCoef;
    int    swellPluckLeft;
    int    swellFlushLeft;
    int    swellPrevVoiced;
    int    swellGotOnset;
    /* WP-92: Choir Tone (Wet-Bus-Shelves) und Portamento-Modus. */
    PL_ATOMIC_FLOAT choirBassDb;
    PL_ATOMIC_FLOAT choirAirDb;
    int    portamentoMode;     /* PL_PORTAMENTO_* */
    int    phaseLock;          /* WP-45/E.3-Modus: 0=Aus, 1=Phase-Lock, 2=Gebiet */
    int    formantMode;        /* WP-60: 0=Ignore, 1=Preserve, 2=Remove */
    int    formantModel;       /* Paket H: 0=Nativ, >=1=NN-Modell          */
    double formantShift;       /* WP-62: 1.0=Erhalt, 0.0=wandert mit */
    double formantMix;         /* WP-70a: Praegestaerke 0..1          */
    int    lpcOrder;           /* WP-62-Rest: LPC-Ordnung 4..64       */
    /* WP-110b: Voice Character. Der Live-Parameter laeuft ueber
     * humVoiceCharPct; je Stimme ein eigener Residual-Shaper.
     * voiceCharWasActive dient dem sauberen Reset beim Rueckwechsel auf
     * 0 % (bit-identischer Bypass). */
    PL_VoiceChar voiceChar[PL_MAX_VOICES];
    int          voiceCharWasActive[PL_MAX_VOICES];
    PL_ATOMIC_FLOAT pitchOffsetSemis; /* globaler Halbton-Offset (alle Noten) */
    /* Paket M: MIDI-Expressivitaet */
    PL_ATOMIC_FLOAT velocityDepth;    /* 0..1 */
    PL_ATOMIC_FLOAT modDepthCents;    /* 0..200 ct */
    PL_ATOMIC_INT   aftertouchMode;   /* PL_AftertouchMode */
    PL_ATOMIC_FLOAT modWheelTarget;   /* 0..1 (CC1) */
    float           modWheelCur;      /* 0..1 geglaettet (~20 ms) */
    double          lfoPhase[PL_MAX_VOICES]; /* deterministische LFO-Phase je Stimme */
    /* WP-114: per-voice ADSR mirrors + dry-stream override for Freeze. */
    PL_ATOMIC_FLOAT envAttackMs;
    PL_ATOMIC_FLOAT envDecayMs;
    PL_ATOMIC_FLOAT envSustainPct;
    PL_ATOMIC_FLOAT envReleaseMs;
    PL_ATOMIC_INT   harmonyEnvEnabled;
    const float*    dryOverride;
    int             dryOverrideLen;
    /* WP-46 Schritt 2: Gate-Wunsch von aussen (0 neutral, 1 offen, 2 zu).
     * Atomarer Spiegel: Control-Thread setzt, Audio-Pfad liest einmal pro
     * Block. Default 0 = heutiges Verhalten (aus den Stimmen ableiten). */
    PL_ATOMIC_INT   gateOverride;

    /* Auto-AGC (latenzausgerichtet, mit Pausen-Freeze) */
    float  agcGain;
    float  inRmsSlow;
    float  wetRmsSlow;
    float  inRmsFast;
    float  wetRmsFast;
    float  agcCoef;
    float  agcRmsCoef;
    float  agcFastCoef;
    int    agcHoldLeft;
    int    agcWasActive;

    /* Dry/Wet-Mischung, Dry-Ring, Wet-Gate und Limiter (WP-26/S5b): eine
     * PL_Mix-Instanz ersetzt die frueher hier eingebaute Mischung und den
     * Peak-Limiter. Sie wird ausschliesslich im Sample-Pfad verwendet (keine
     * Allokation im Audio-Thread; Allokation nur in create/prepare). */
    PL_Mix* mix;

    /* Diagnose */
    float  lastWetRms;

    /* WP-DPF-UI: additive Live-Telemetrie fuer den Engine X-Ray. Nur
     * entspannte Atomics, keine Aenderung am Klang oder an Parametern. */
    PL_ATOMIC_FLOAT uiBbHarmRms;
    PL_ATOMIC_FLOAT uiBbPercRms;
    PL_ATOMIC_FLOAT uiAgcGain;
    PL_ATOMIC_FLOAT uiTbEnvPeak;

    /* Allokationsfreie Stimmen-Laufzaehler (WP: Idle-Skip/Priming), atomar. */
    PL_ATOMIC_ULL ctrProcessed;
    PL_ATOMIC_ULL ctrSkipped;
    PL_ATOMIC_ULL ctrPrimeBlocks;
    PL_ATOMIC_ULL ctrFrames;
};

/* Internal cross-TU helpers (pl_pe_* prefix). */
float  pl_pe_sanitize(float v);
double pl_pe_frame_rms(const float* x, int n);

int    pl_pe_nominal_motor_delay(int motor, int fftSize, int psyncWindowMs,
                                 double sampleRate);
int    pl_pe_nominal_base_latency(int motor, int fftSize, int psyncWindowMs,
                                  double sampleRate, int beatboxEnabled,
                                  int lpcLookSamples);
int    pl_pe_nominal_sync_delay(int base, double sampleRate,
                                int detectorSyncMode, int syncActive,
                                float effMs, int syncRingLen);
int    pl_pe_motor_delay(const PL_PolyEngine* eng);
int    pl_pe_base_latency(const PL_PolyEngine* eng);
int    pl_pe_sync_delay_samples(const PL_PolyEngine* eng);
int    pl_pe_latency(const PL_PolyEngine* eng);

void   pl_pe_reset_vibrato_lfo(PL_PolyEngine* eng);
void   pl_pe_update_pitch_snap_state(PL_PolyEngine* eng, int nSamples);
float  pl_pe_note_factor(const PL_PolyEngine* eng, int note);
float  pl_pe_voice_vib_semis(const PL_PolyEngine* eng, int v,
                             const PL_Voice* vo, int* activeOut);
float  pl_pe_note_factor_float_ex(const PL_PolyEngine* eng, double midi,
                                  float extraSemis);
float  pl_pe_voice_target_factor_note_v(const PL_PolyEngine* eng, int v,
                                        const PL_Voice* vo, int note,
                                        int* vibActiveOut);
float  pl_pe_voice_target_factor_v(const PL_PolyEngine* eng, int v,
                                   const PL_Voice* vo, int* vibActiveOut);
float  pl_pe_voice_base_target_factor_v(const PL_PolyEngine* eng,
                                        const PL_Voice* vo);
float  pl_pe_voice_effective_factor_now(const PL_PolyEngine* eng, int v,
                                        const PL_Voice* vo);
int    pl_pe_is_det_midi_voice(const PL_PolyEngine* eng, const PL_Voice* vo);
void   pl_pe_update_frame_factors(PL_PolyEngine* eng, int nV);
void   pl_pe_refresh_pans(PL_PolyEngine* eng, int nV);

#endif /* PL_POLY_ENGINE_INTERNAL_H_INCLUDED */
