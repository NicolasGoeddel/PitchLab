/*
 * PitchLab - Poly-Engine (Meilenstein P6, Polyphonie/Harmonisierung)
 *
 * Ebene ueber dem Voice-Pool: gemeinsamer 128-Sample-FIFO/Hop, Note->Faktor,
 * Gain-Management (voiceMix), deterministische Dekorrelation, Peak-Limiter
 * (-0.3 dBFS) und Dry/Wet. Die Pitch-Algorithmik selbst (sparta_pitch_shift.c)
 * bleibt unangetastet.
 *
 * Keine Allokation/Locks/Logs im Sample-Pfad.
 */

#include "pl_poly_engine.h"
#include "sparta_pitch_shift.h"
#include "pl_latency.h"
#include "pl_mix.h"
#include "pl_psync.h"    /* dritter Motor: pitch-synchrone FFT */
#include "pl_wsola.h"    /* vierter Motor: WSOLA (Paket D) */
#include "pl_multires.h" /* fuenfter Motor: 2-Band Multi-Res FFT (Paket F) */
#include "pl_transient_bypass.h" /* Paket D: Unvoiced-/Transienten-Bypass */
#include "pl_beatbox_sep.h"      /* Paket G: Echtzeit-Beatbox-/Gesangs-Trennung */
#include "pl_lpc.h"      /* WP-61: Anregung/Klangkoerper (Formant-Erhalt) */
#include "pl_voice_char.h" /* WP-110: Residual-Timbre-Shaping */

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

/* WP-34: Grenz-Saeuberung des Engine-Eingangs. NaN/Inf -> 0, Denormale
 * (|v| < 1e-20, < -400 dBFS) -> 0. Damit gelangt kein nicht-endlicher Wert in
 * FIFO/Stimmen-Engines; legitime Signale bleiben bit-genau unveraendert. */
#define PL_POLY_DENORMAL_EPS ( 1.0e-20f )
static float pl_poly_sanitize(float v)
{
    if (!isfinite(v))
        return 0.0f;
    if (fabsf(v) < PL_POLY_DENORMAL_EPS)
        return 0.0f;
    return v;
}

/* Effektivwert eines Frames (Kanal 0). Nur fuer die Pegel-Vorbelegung der
 * Formant-Blende (Fix WP-72) - kein Sample-Pfad, keine Allokation. */
static double poly_frame_rms(const float* x, int n)
{
    double s = 0.0;
    int i;
    if (x == NULL || n <= 0)
        return 0.0;
    for (i = 0; i < n; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)n);
}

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

/* ------------------------------------------------------------------------- */
/*                                Helfer                                     */
/* ------------------------------------------------------------------------- */

/* Audit E / P1.8b: EINE Nominal-Latenzformel fuer Engine UND DpfPresets.
 * Die Motor-Verzoegerung ist die reine Motorlatenz (ohne Frame-FIFO). */
static int poly_nominal_motor_delay(int motor, int fftSize, int psyncWindowMs,
                                    double sampleRate)
{
    const double sr = (sampleRate > 0.0) ? sampleRate : 48000.0;
    const int fft = (fftSize > 0) ? fftSize : PL_POLY_FFT_SIZE;
    if (motor == PL_VOICE_MOTOR_PSOLA)
        return pl_psola_nominal_latency(sr);
    if (motor == PL_VOICE_MOTOR_PSYNC)
        return pl_psync_nominal_latency(psyncWindowMs, sr);
    if (motor == PL_VOICE_MOTOR_WSOLA)
        return pl_wsola_nominal_latency(sr);
    if (motor == PL_VOICE_MOTOR_MULTIRES)
        return pl_multires_nominal_latency(fft);
    return fft;
}

static int poly_nominal_base_latency(int motor, int fftSize, int psyncWindowMs,
                                     double sampleRate, int beatboxEnabled,
                                     int lpcLookSamples)
{
    const double sr = (sampleRate > 0.0) ? sampleRate : 48000.0;
    int base;
    const int motorDelay =
        poly_nominal_motor_delay(motor, fftSize, psyncWindowMs, sr);

    if (motor == PL_VOICE_MOTOR_PSOLA
        || motor == PL_VOICE_MOTOR_PSYNC
        || motor == PL_VOICE_MOTOR_WSOLA
        || motor == PL_VOICE_MOTOR_MULTIRES) {
        base = PL_POLY_FRAME_SIZE + motorDelay;
    } else {
        base = pl_latency_samples(motorDelay);
    }
    if (beatboxEnabled != 0)
        base += pl_beatbox_sep_nominal_latency(sr);
    /* WP-111: einzige Quelle fuer die Lookahead-Zusatzlatenz (+6,7 ms). */
    if (lpcLookSamples > 0)
        base += lpcLookSamples;
    return base;
}

/* WP-96 Teil A/B: zusaetzliche Verzoegerung, damit die Motorlatenz die
 * gewaehlte Ziel-Latenz erreicht. Im Modus OFF sowie in Modi ohne
 * Tonhoehenabhaengigkeit (Free, Fixed Stack; MIDI + Fixed Root setzt der
 * Aufrufer ueber syncActive = 0) ist sie exakt 0. Nie negativ, gedeckelt
 * durch PL_MIX_MAX_LATENCY und den vorallokierten syncRing. */
static int poly_nominal_sync_delay(int base, double sampleRate,
                                   int detectorSyncMode, int syncActive,
                                   float effMs, int syncRingLen)
{
    int target, extra, maxExtra;
    if (!(sampleRate > 0.0))
        return 0;
    if (detectorSyncMode == PL_POLY_SYNC_OFF)
        return 0;
    if (!syncActive)
        return 0; /* 0 ms in Free / Fixed Root! */
    if (!(effMs > 0.5f))
        return 0;
    target = (int)llround((double)effMs * 0.001 * sampleRate);
    if (target <= base)
        return 0;
    extra = target - base;
    maxExtra = PL_MIX_MAX_LATENCY - base;
    if (maxExtra < 0)
        maxExtra = 0;
    if (extra > maxExtra)
        extra = maxExtra;
    if (syncRingLen > 0 && extra >= syncRingLen)
        extra = syncRingLen - 1;
    return extra;
}

/* WP-96: naechste Zweierpotenz >= v (mindestens 256). */
static int poly_next_pow2(int v)
{
    int p = 256;
    while (p < v)
        p <<= 1;
    return p;
}

/* Gemeldete Gruppenlaufzeit des Wet-Pfads (Wrapper um die Nominalformel). */
static int poly_motor_delay(const PL_PolyEngine* eng)
{
    if (eng == NULL)
        return PL_POLY_FFT_SIZE;
    return poly_nominal_motor_delay(eng->motor, eng->fftSize,
                                    eng->psyncWindowMs, eng->sampleRate);
}

/* Grundlatenz des Motors ohne Detector-Sync-Lookahead. */
static int poly_base_latency(const PL_PolyEngine* eng)
{
    if (eng == NULL)
        return poly_nominal_base_latency(PL_VOICE_MOTOR_VOCODER,
                                         PL_POLY_FFT_SIZE, 40, 0.0, 0, 0);
    return poly_nominal_base_latency(
        eng->motor, eng->fftSize, eng->psyncWindowMs, eng->sampleRate,
        (eng->beatboxBypass != 0) ? 1 : 0, eng->lpcLookSamples);
}

/* WP-96 Teil A/B: zusaetzliche Verzoegerung aus dem Motor-Zustand. */
static int poly_sync_delay_samples(const PL_PolyEngine* eng)
{
    float effMs;
    if (eng == NULL || !(eng->sampleRate > 0.0))
        return 0;
    if (eng->detectorSyncMode == PL_POLY_SYNC_AUTO)
        effMs = eng->detectorSyncAutoMs;
    else
        effMs = eng->detectorSyncMs;
    return poly_nominal_sync_delay(poly_base_latency(eng), eng->sampleRate,
                                   eng->detectorSyncMode,
                                   eng->syncActiveForMode, effMs,
                                   eng->syncRingLen);
}

/* Einzige Latenzquelle der Engine: Grundlatenz + Sync-Lookahead. */
static int poly_latency(const PL_PolyEngine* eng)
{
    return poly_base_latency(eng) + poly_sync_delay_samples(eng);
}

static void reset_vibrato_lfo(PL_PolyEngine* eng)
{
    int v;
    if (eng == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        const double frac = fmod((double)v * 0.61803398875, 1.0);
        eng->lfoPhase[v] = 2.0 * 3.14159265358979323846 * frac;
    }
}

/* Globaler Halbton-Offset (pitchSemitones) plus optionaler Vibrato-Offset
 * und Faktor-Grenzen. Bei extraSemis == 0 bit-identisch zum Bestand. */
static float poly_apply_offset_and_clamp_ex(const PL_PolyEngine* eng,
                                            double f, float extraSemis)
{
    float off = PL_ATOMIC_LOAD_RLX(&eng->pitchOffsetSemis);
    float total = off + extraSemis;
    if (isfinite(total) && total != 0.0f)
        f *= exp2((double)total / 12.0);

    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < SPARTA_PITCH_SHIFT_MIN_FACTOR)
        f = SPARTA_PITCH_SHIFT_MIN_FACTOR;
    if (f > SPARTA_PITCH_SHIFT_MAX_FACTOR)
        f = SPARTA_PITCH_SHIFT_MAX_FACTOR;
    return (float)f;
}

/* WP-118: Unified Pitch Snap/Pull tracker (block rate, no allocations).
 * Locks the detected chromatic note with +-0.65 st hysteresis / 28 ms step
 * debounce, then tracks the residual deviation for Pitch Snap and Pitch Pull.
 * In Fixed Root / Free / Fixed Stack the reference mode returns immediately. */
static void poly_update_pitch_snap_state(PL_PolyEngine* eng, int nSamples)
{
    const float dtMs = (eng->sampleRate > 0.0 && nSamples > 0)
        ? (float)((double)nSamples * 1000.0 / eng->sampleRate) : 0.0f;
    float snapPct;
    float pullSec;
    double a4;
    double inputMidi;
    int qNow;
    double dev;
    double devAfterPull;
    double snap01;

    if (PL_ATOMIC_LOAD_RLX(&eng->refMode) != PL_POLY_REF_SNAP_TO_NOTE) {
        eng->snapKeptDev = 0.0;
        return;
    }

    snapPct = PL_ATOMIC_LOAD_RLX(&eng->pitchSnapPct);
    if (!isfinite(snapPct)) snapPct = 100.0f;
    if (snapPct < 0.0f) snapPct = 0.0f;
    if (snapPct > 100.0f) snapPct = 100.0f;
    pullSec = PL_ATOMIC_LOAD_RLX(&eng->pitchPullSec);
    if (!isfinite(pullSec)) pullSec = 0.0f;
    if (pullSec < 0.0f) pullSec = 0.0f;
    if (pullSec > 4.0f) pullSec = 4.0f;

    if (!eng->detVoiced || !(eng->detF0 > 0.0f) || !isfinite(eng->detF0)) {
        eng->snapUnvoicedMs = fminf(eng->snapUnvoicedMs + dtMs, 1000.0f);
        if (eng->snapUnvoicedMs >= PL_POLY_SNAP_PAUSE_MS) {
            eng->snapOnsetPending = 1;
            eng->snapCandMidi = -1;
            eng->snapCandHoldMs = 0.0f;
            eng->snapSlowDrift = 0.0;
        }
        return;
    }

    eng->snapUnvoicedMs = 0.0f;
    a4 = (eng->a4 > 0.0f && isfinite(eng->a4)) ? (double)eng->a4 : 440.0;
    inputMidi = 69.0 + 12.0 * log2((double)eng->detF0 / a4);
    qNow = (int)floor(inputMidi + 0.5);

    if (!eng->snapRefInit || eng->snapOnsetPending) {
        /* Cold start or fresh phrase: lock immediately (zero attack lag). */
        eng->snapRefMidi = qNow;
        eng->snapRefInit = 1;
        eng->snapOnsetPending = 0;
        eng->snapCandMidi = -1;
        eng->snapCandHoldMs = 0.0f;
        eng->snapSlowDrift = 0.0;
    } else if (fabs(inputMidi - (double)eng->snapRefMidi)
               <= PL_POLY_SNAP_HYST_SEMIS) {
        eng->snapCandMidi = -1;
        eng->snapCandHoldMs = 0.0f;
    } else {
        if (eng->snapCandMidi < 0
            || fabs(inputMidi - (double)eng->snapCandMidi)
                   > PL_POLY_SNAP_HYST_SEMIS) {
            eng->snapCandMidi = qNow;
            eng->snapCandHoldMs = dtMs;
        } else {
            eng->snapCandHoldMs += dtMs;
        }
        if (eng->snapCandHoldMs >= PL_POLY_SNAP_STEP_MS) {
            eng->snapRefMidi = eng->snapCandMidi;
            eng->snapCandMidi = -1;
            eng->snapCandHoldMs = 0.0f;
            eng->snapSlowDrift = 0.0;
        }
    }

    dev = inputMidi - (double)eng->snapRefMidi;
    if (dev > 1.0) dev = 1.0;
    if (dev < -1.0) dev = -1.0;
    devAfterPull = dev;
    if (pullSec > 0.02f && dtMs > 0.0f) {
        const double dtSec = (double)dtMs * 0.001;
        const double alpha = 1.0 - exp(-dtSec / (double)pullSec);
        if (eng->snapSlowDrift == 0.0) {
            if (dev != 0.0)
                eng->snapSlowDrift = dev * alpha;
        } else {
            eng->snapSlowDrift += (dev - eng->snapSlowDrift) * alpha;
            devAfterPull = dev - eng->snapSlowDrift;
        }
    } else {
        eng->snapSlowDrift = 0.0;
    }
    snap01 = (snapPct < 0.0f) ? 0.0
           : ((snapPct > 100.0f) ? 1.0 : (double)snapPct * 0.01);
    eng->snapKeptDev = (snap01 >= 0.995) ? 0.0
                     : (devAfterPull * (1.0 - snap01));
}

/* Note -> Pitch-Faktor gemaess pitchReference (Spezifikation G.2). */
static float note_factor_ex(const PL_PolyEngine* eng, int note, float extraSemis)
{
    double f = 1.0;

    if (note < 0)
        return 1.0f;

    const double a4 = (eng->a4 > 0.0f && isfinite((double)eng->a4))
        ? (double)eng->a4 : 440.0;

    switch (PL_ATOMIC_LOAD_RLX(&eng->refMode)) {
        case PL_POLY_REF_SNAP_TO_NOTE: {
            /* WP-118: Target Note mit einheitlichem Pitch Snap/Pull.
             * 100 % Pitch Snap bleibt exakt der bisherige Target-Note-Faktor. */
            if (eng->detVoiced && eng->detF0 > 0.0f) {
                const double snapPct =
                    (double)PL_ATOMIC_LOAD_RLX(&eng->pitchSnapPct);
                if (snapPct >= 99.5) {
                    /* 100 % Pitch Snap: exakt Target Note (bit-identisch). */
                    double fn = a4 * exp2(((double)note - 69.0) / 12.0);
                    f = fn / (double)eng->detF0;
                } else {
                    const double inputMidi = 69.0
                        + 12.0 * log2((double)eng->detF0 / a4);
                    double keptDev;
                    if (eng->snapRefInit) {
                        keptDev = eng->snapKeptDev;
                    } else {
                        /* Cold noteOn before first process block. */
                        const double refN = floor(inputMidi + 0.5);
                        const double snap01 = (snapPct < 0.0) ? 0.0
                                            : (snapPct * 0.01);
                        keptDev = (inputMidi - refN) * (1.0 - snap01);
                    }
                    f = exp2((((double)note - inputMidi) + keptDev) / 12.0);
                }
            } else {
                f = 1.0;
            }
            break;
        }
        case PL_POLY_REF_FIXED_A4:
        default:
            /* Referenz-Note einstellbar (Default 69 = A4 -> bisheriges
             * Verhalten). Unabhaengig von der Detection. */
            f = (440.0 / a4)
                * exp2(((double)note - (double)eng->fixedReferenceNote) / 12.0);
            break;
    }

    return poly_apply_offset_and_clamp_ex(eng, f, extraSemis);
}

static float note_factor(const PL_PolyEngine* eng, int note)
{
    return note_factor_ex(eng, note, 0.0f);
}

static float voice_vib_semis(const PL_PolyEngine* eng, int v,
                             const PL_Voice* vo, int* activeOut)
{
    float depthCents, effMod;
    if (activeOut != NULL)
        *activeOut = 0;
    if (eng == NULL || v < 0 || v >= PL_MAX_VOICES)
        return 0.0f;
    depthCents = PL_ATOMIC_LOAD_RLX(&eng->modDepthCents);
    if (!isfinite(depthCents) || depthCents <= 0.0f)
        return 0.0f;
    effMod = eng->modWheelCur;
    if (PL_ATOMIC_LOAD_RLX(&eng->aftertouchMode) == PL_AFTERTOUCH_VIBRATO
        && vo != NULL && vo->voiceAtCur > effMod) {
        effMod = vo->voiceAtCur;
    }
    if (effMod <= 1e-6f)
        return 0.0f;
    if (activeOut != NULL)
        *activeOut = 1;
    return (depthCents / 100.0f) * effMod * (float)sin(eng->lfoPhase[v]);
}

/* Ziel-Faktor einer Stimme: externer Override (REFERENCE) oder
 * Notenmathematik, jeweils mit Pro-Stimme-Vibrato. Ohne Modulation
 * bit-identisch zu note_factor(). */
static float voice_target_factor_note_v(const PL_PolyEngine* eng, int v,
                                        const PL_Voice* vo, int note,
                                        int* vibActiveOut)
{
    float vibSemis = voice_vib_semis(eng, v, vo, vibActiveOut);
    /* WP-82: organischer Drift + Onset-Scoop wirken wie Vibrato auf den
     * Faktor. Bei Bypass (amount = 0) ist humSemis exakt 0.0f; die Addition
     * ist dann eine bit-identische Identitaet. */
    {
        const float humSemis = pl_humanize_voice_semis(eng->humanize, v);
        if (humSemis != 0.0f) {
            vibSemis += humSemis;
            if (vibActiveOut != NULL)
                *vibActiveOut = 1;
        }
    }
    if (vo != NULL && vo->factorOverrideValid)
        return poly_apply_offset_and_clamp_ex(eng, (double)vo->factorOverride,
                                              vibSemis);
    return note_factor_ex(eng, note, vibSemis);
}

static float voice_target_factor_v(const PL_PolyEngine* eng, int v,
                                   const PL_Voice* vo, int* vibActiveOut)
{
    return voice_target_factor_note_v(eng, v, vo,
                                      (vo != NULL) ? vo->note : -1,
                                      vibActiveOut);
}

/* Unmoduliertes Basis-Faktor-Ziel einer Stimme (ohne Vibrato, ohne
 * Humanizer). Dient als Glide-Ziel, damit Glide strikt VOR Humanizer und
 * Vibrato laeuft (keine Daempfung von Pitch Drift / Onset Scoop). */
static float voice_base_target_factor_v(const PL_PolyEngine* eng,
                                        const PL_Voice* vo)
{
    if (vo != NULL && vo->factorOverrideValid)
        return poly_apply_offset_and_clamp_ex(eng, (double)vo->factorOverride,
                                              0.0f);
    return note_factor_ex(eng, (vo != NULL) ? vo->note : -1, 0.0f);
}

/* WP-92 (Follow-up): Faktor-Berechnung fuer GEBROCHENE MIDI-Lagen. Die
 * ganzzahligen Pfade (note_factor_ex) bleiben unveraendert; diese Variante
 * interpoliert SNAP_TO_NOTE/FIXED_A4 stetig, damit der Glide zwischen zwei
 * Noten ohne Sprung laeuft. */
static float note_factor_float_ex(const PL_PolyEngine* eng, double midi,
                                  float extraSemis)
{
    double f = 1.0;

    if (!isfinite(midi) || midi < 0.0)
        return 1.0f;

    const double a4 = (eng->a4 > 0.0f && isfinite((double)eng->a4))
        ? (double)eng->a4 : 440.0;

    switch (PL_ATOMIC_LOAD_RLX(&eng->refMode)) {
        case PL_POLY_REF_SNAP_TO_NOTE:
            if (eng->detVoiced && eng->detF0 > 0.0f) {
                const double snapPct =
                    (double)PL_ATOMIC_LOAD_RLX(&eng->pitchSnapPct);
                if (snapPct >= 99.5) {
                    f = (a4 * exp2((midi - 69.0) / 12.0))
                        / (double)eng->detF0;
                } else {
                    const double inputMidi = 69.0
                        + 12.0 * log2((double)eng->detF0 / a4);
                    double keptDev;
                    if (eng->snapRefInit) {
                        keptDev = eng->snapKeptDev;
                    } else {
                        const double refN = floor(inputMidi + 0.5);
                        const double snap01 = (snapPct < 0.0) ? 0.0
                                            : (snapPct * 0.01);
                        keptDev = (inputMidi - refN) * (1.0 - snap01);
                    }
                    f = exp2((midi - inputMidi + keptDev) / 12.0);
                }
            } else {
                f = 1.0;
            }
            break;
        case PL_POLY_REF_FIXED_A4:
        default:
            f = (440.0 / a4)
                * exp2((midi - (double)eng->fixedReferenceNote) / 12.0);
            break;
    }

    return poly_apply_offset_and_clamp_ex(eng, f, extraSemis);
}

/* Nur Modulation (Vibrato + Humanize) auf einen bereits bezogenen Faktor
 * anwenden; der Halbton-Offset steckt dort schon drin. */
static float poly_apply_extra_and_clamp(const PL_PolyEngine* eng, double f,
                                        float extraSemis)
{
    (void)eng;
    if (isfinite(extraSemis) && extraSemis != 0.0f)
        f *= exp2((double)extraSemis / 12.0);
    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < (double)SPARTA_PITCH_SHIFT_MIN_FACTOR)
        f = (double)SPARTA_PITCH_SHIFT_MIN_FACTOR;
    if (f > (double)SPARTA_PITCH_SHIFT_MAX_FACTOR)
        f = (double)SPARTA_PITCH_SHIFT_MAX_FACTOR;
    return (float)f;
}

/* Vibrato- und Humanize-Anteil einer Stimme in Halbtoenen. */
static float poly_voice_mod_semis(const PL_PolyEngine* eng, int v,
                                  const PL_Voice* vo, int* vibActiveOut)
{
    float mod = voice_vib_semis(eng, v, vo, vibActiveOut);
    mod += pl_humanize_voice_semis(eng->humanize, v);
    return mod;
}

/* Aktueller Basis-Faktor einer Stimme (Glide-Lage oder FREE-Gleitwert) mit
 * Modulation. Reine Berechnung, veraendert keinen Zustand. */
static float poly_voice_effective_factor_now(const PL_PolyEngine* eng, int v,
                                             const PL_Voice* vo)
{
    int vibActive = 0;
    const float modSemis = poly_voice_mod_semis(eng, v, vo, &vibActive);

    if (vo->glideCurMidi >= 0.0f)
        return note_factor_float_ex(eng, (double)vo->glideCurMidi, modSemis);
    return poly_apply_extra_and_clamp(eng, (double)vo->glideCurFactor,
                                      modSemis);
}

/* WP-100b/WP-118: Detektor-getriebenes MIDI-Tracking (Target Note), bei dem
 * der Pitch-Faktor durch die live detektierte f0 teilt (ohne externe
 * factorOverride-Modi wie Sidechain / Scale / MIDI Chord / Fixed Stack).
 * Hier steuert `Glide` ausschliesslich das MIDI-Portamento
 * (`vo->glideCurMidi`) und die Pitch-Offset-Glaettung, NIEMALS das
 * Nachziehen der live Gesangskompensation (fn / f0) oder den Ansatz von 1.0
 * herunter. */
static int poly_is_det_midi_voice(const PL_PolyEngine* eng,
                                  const PL_Voice* vo)
{
    const int ref = PL_ATOMIC_LOAD_RLX(&eng->refMode);
    if (vo == NULL || vo->factorOverrideValid)
        return 0;
    return (ref == PL_POLY_REF_SNAP_TO_NOTE) ? 1 : 0;
}

/* Einmal pro PL_POLY_FRAME_SIZE: Glide-Lage fortschreiben und den Basis-Faktor
 * fuer die Motoren berechnen. Bei aktiver Glide-/Modulationsbahn wird der
 * Motor-Faktor gesnappt (die Glaettung kommt aus dieser Funktion); der alte
 * Pfad bleibt unberuehrt, wenn nichts davon aktiv ist. */
static void poly_update_frame_factors(PL_PolyEngine* eng, int nV)
{
    double dtMs;
    int v;

    if (eng == NULL || eng->pool == NULL || !(eng->sampleRate > 0.0))
        return;
    dtMs = (double)PL_POLY_FRAME_SIZE * 1000.0 / eng->sampleRate;

    for (v = 0; v < nV && v < PL_MAX_VOICES; ++v) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        float modSemis;
        int vibActive = 0;
        int glideActive;
        float eff;

        if (vo == NULL)
            continue;

        eng->frameFactor[v] = (isfinite(vo->factor) && vo->factor > 0.0f)
                                  ? vo->factor : 1.0f;

        if (!pl_voice_pool_voice_needs_process(eng->pool, v))
            continue;

        modSemis = poly_voice_mod_semis(eng, v, vo, &vibActive);
        glideActive = (vo->glideCurMidi >= 0.0f);

        if (glideActive) {
            const int detOkNow = eng->detVoiced
                || (PL_ATOMIC_LOAD_RLX(&eng->refMode) == PL_POLY_REF_FIXED_A4);
            int snapped = 0;

            /* Waehrend des Primings bleibt die Lage stehen; der stumme
             * Vorlauf darf den hoerbaren Glide nicht verbrauchen. */
            if (vo->state != PL_VOICE_PRIMING) {
                if (eng->glideMs > 0.0f && dtMs > 0.0) {
                    const float tgtMidi = (float)vo->note;
                    const float alpha = (float)(1.0 - exp(-dtMs
                        / (double)eng->glideMs));
                    vo->glideCurMidi += (tgtMidi - vo->glideCurMidi) * alpha;
                    if (fabsf(vo->glideCurMidi - tgtMidi) < 0.001f) {
                        vo->glideCurMidi = tgtMidi;
                        snapped = 1;
                    }
                } else {
                    vo->glideCurMidi = (float)vo->note;
                    snapped = 1;
                }
            }

            if (!detOkNow) {
                /* Detection kurz weg (Atempause): unmodulierte Lage halten,
                 * die Modulation aber weiterhin exakt einmal aufsetzen. */
                eff = poly_apply_extra_and_clamp(eng,
                                                 (double)vo->glideCurFactor,
                                                 modSemis);
            } else {
                eff = note_factor_float_ex(eng, (double)vo->glideCurMidi,
                                           modSemis);
                /* WP-99b: glideCurFactor bleibt IMMER unmoduliert. Nur so
                 * kann spaeter (Snap-Ende, Atempause) keine veraltete
                 * Modulation mehrfach aufaddiert werden. */
                vo->glideCurFactor = note_factor_float_ex(
                    eng, (double)vo->glideCurMidi, 0.0f);
            }
            eng->frameFactor[v] = eff;

            if (vo->state == PL_VOICE_PRIMING) {
                vo->appliedFactor = 0.0f;
            } else {
                pl_voice_pool_snap_dsp_factor(eng->pool, v, eff);
                if (snapped) {
                    /* Glide abgeschlossen: zurueck auf den normalen Pfad.
                     * Der Wert ist identisch (gebrochene Lage == Zielnote),
                     * danach uebernimmt wieder die Motor-Glaettung fuer
                     * Offset-/Harmonie-Bewegungen. */
                    vo->glideCurMidi = -1.0f;
                    vo->glideCurFactor = vo->factor;
                }
            }
            continue;
        }

        if (vibActive != 0 || modSemis != 0.0f) {
            const int detOkNow = eng->detVoiced
                || (PL_ATOMIC_LOAD_RLX(&eng->refMode) == PL_POLY_REF_FIXED_A4)
                || vo->factorOverrideValid;
            /* Nicht-MIDI/FREE-Glide: Basis weich auf das Noten-Ziel fuehren,
             * Modulation danach aufsetzen.
             * WP-100b: In stimmlosen Pausen (detOkNow == 0) wird die letzte
             * gueltige Basis-Lage GEHALTEN statt auf 1.0 zu driften. */
            if (vo->glideCurFactor <= 0.0f || !isfinite(vo->glideCurFactor))
                vo->glideCurFactor = vo->factor;
            if (detOkNow) {
                if (eng->glideMs > 0.0f && dtMs > 0.0) {
                    const float tgt = vo->factor;
                    const float alpha = (float)(1.0 - exp(-dtMs
                        / (double)eng->glideMs));
                    vo->glideCurFactor += (tgt - vo->glideCurFactor) * alpha;
                    if (fabsf(tgt - vo->glideCurFactor) < 1.0e-4f * tgt)
                        vo->glideCurFactor = tgt;
                } else {
                    vo->glideCurFactor = vo->factor;
                }
            }
            eff = poly_apply_extra_and_clamp(eng, (double)vo->glideCurFactor,
                                             modSemis);
            eng->frameFactor[v] = eff;

            if (vo->state == PL_VOICE_PRIMING)
                vo->appliedFactor = 0.0f;
            else
                pl_voice_pool_snap_dsp_factor(eng->pool, v, eff);
            continue;
        }
    }
}

/* Halbton-Lage einer Stimme (12*log2(faktor)). Da alle Stimmen dasselbe
 * Eingangssignal pitch-shiften, ist der Faktor ein direktes Mass fuer die
 * Tonhoehe -> Verteilung in Halbtoenen (musikalisch gleichmaessig), nicht in
 * Hz. */
static float voice_semitones(float factor)
{
    if (!isfinite(factor) || factor <= 0.0f)
        return 0.0f;
    return 12.0f * (float)log2((double)factor);
}

/* Berechnet die pan-POSITIONEN nach Tonhoehe (nicht nach Stimmen-ID) und
 * reicht sie als Ziele an den Pool weiter (der Pool glaettet ~100 ms).
 *
 *  - spread=0: alle mittig.
 *  - spread=1: tiefster klingender Ton -> ganz links, hoechster -> ganz
 *    rechts, dazwischen linear in Halbtoenen.
 *  - nur eine klingende Stimme: mittig.
 *  - Alle Stimmen sind gleichberechtigte Noten (kein Carrier-Sonderfall).
 *  - Mono-Ausgang: keine Wirkung (Pool haelt Gains 1.0). */
static void refresh_pans(PL_PolyEngine* eng, int nV)
{
    float semi[PL_MAX_VOICES];
    int   idx[PL_MAX_VOICES];
    int   count = 0, haveMinMax = 0, v, i;
    float smin = 0.0f, smax = 0.0f;

    if (eng->nChannels < 2)
        return; /* Mono: Spread ohne Wirkung */

    /* WP-81d: In Scale / MIDI Chord liefert die Harmony-Aufloesung bereits
     * symmetrische, mittig verankerte Positionen. Der Bass bleibt dort
     * centered (bzw. eng +-0.15), die Oberstimmen paaren sich L/R. MIDI Poly
     * setzt harmonyPanActive nie und laeuft unveraendert unten durch. */
    if (eng->harmonyPanActive != 0) {
        const float spread = PL_ATOMIC_LOAD_RLX(&eng->spread);
        for (v = 0; v < nV && v < PL_MAX_VOICES; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            float pos;
            if (vo == NULL)
                continue;
            pos = eng->harmonyPan[v] * spread;
            if (pos < -1.0f) pos = -1.0f;
            if (pos >  1.0f) pos =  1.0f;
            pl_voice_pool_set_pan_position(eng->pool, v, pos);
        }
        return;
    }

    for (v = 0; v < nV && v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        int sounding;
        float s;

        if (vo == NULL)
            continue;

        sounding = (vo->state != PL_VOICE_IDLE && vo->gain > 1e-4f);

        if (!sounding) {
            pl_voice_pool_set_pan_position(eng->pool, v, 0.0f);
            continue;
        }

        s = voice_semitones(vo->factor);
        semi[count] = s;
        idx[count]  = v;
        count++;
        if (!haveMinMax) { smin = smax = s; haveMinMax = 1; }
        else { if (s < smin) smin = s; if (s > smax) smax = s; }
    }

    {
        const float spread = PL_ATOMIC_LOAD_RLX(&eng->spread);
        const int unisonOn =
            (PL_ATOMIC_LOAD_RLX(&eng->unisonMode) != PL_UNISON_OFF);

        if (!unisonOn) {
            /* Exakt die Bestandsformel (Off 1x bleibt bit-identisch). */
            for (i = 0; i < count; i++) {
                float pos = 0.0f;
                if (count > 1 && (smax - smin) > 1e-4f)
                    pos = 2.0f * (semi[i] - smin) / (smax - smin) - 1.0f;
                pos *= spread;
                pl_voice_pool_set_pan_position(eng->pool, idx[i], pos);
            }
        } else if (count > 1) {
            if ((smax - smin) <= 1e-4f) {
                /* Eine Tonhoehe (Mono-Unison oder ein gehaltener Akkordton):
                 * symmetrische lineare Faecherung nach Unison-Rang. */
                int ord[PL_MAX_VOICES];
                for (i = 0; i < count; i++)
                    ord[i] = i;
                for (i = 1; i < count; i++) {
                    int t = ord[i];
                    int j = i - 1;
                    while (j >= 0) {
                        const PL_Voice* a = pl_voice_pool_get_voice(
                            eng->pool, idx[ord[j]]);
                        const PL_Voice* b = pl_voice_pool_get_voice(
                            eng->pool, idx[t]);
                        const int ra = (a != NULL) ? a->unisonRank : 0;
                        const int rb = (b != NULL) ? b->unisonRank : 0;
                        if (ra < rb || (ra == rb && idx[ord[j]] < idx[t]))
                            break;
                        ord[j + 1] = ord[j];
                        --j;
                    }
                    ord[j + 1] = t;
                }
                for (i = 0; i < count; i++) {
                    float pos = -1.0f + 2.0f * (float)i / (float)(count - 1);
                    pos *= spread;
                    pl_voice_pool_set_pan_position(eng->pool, idx[ord[i]],
                                                   pos);
                }
            } else {
                /* Mehrere Tonhoehen: jede Notengruppe faechert symmetrisch um
                 * ihre Tonhoehen-Position; Bass/Chorbalance bleibt erhalten. */
                for (i = 0; i < count; i++) {
                    const PL_Voice* vi =
                        pl_voice_pool_get_voice(eng->pool, idx[i]);
                    const int noteI = (vi != NULL) ? vi->note : -1;
                    const int rankI = (vi != NULL) ? vi->unisonRank : 0;
                    int groupCount = 0, r = 0, j;
                    float basePos, pos;
                    for (j = 0; j < count; j++) {
                        const PL_Voice* vj = pl_voice_pool_get_voice(
                            eng->pool, idx[j]);
                        if (vj != NULL && vj->note == noteI)
                            ++groupCount;
                    }
                    for (j = 0; j < count; j++) {
                        const PL_Voice* vj;
                        int rankJ;
                        if (j == i)
                            continue;
                        vj = pl_voice_pool_get_voice(eng->pool, idx[j]);
                        if (vj == NULL || vj->note != noteI)
                            continue;
                        rankJ = vj->unisonRank;
                        if (rankJ < rankI
                            || (rankJ == rankI && idx[j] < idx[i]))
                            ++r;
                    }
                    basePos = 2.0f * (semi[i] - smin) / (smax - smin) - 1.0f;
                    if (groupCount <= 1)
                        pos = basePos;
                    else
                        pos = basePos * 0.70f
                            + (-0.30f + 0.60f * (float)r
                                            / (float)(groupCount - 1));
                    pos *= spread;
                    if (pos < -1.0f) pos = -1.0f;
                    if (pos >  1.0f) pos =  1.0f;
                    pl_voice_pool_set_pan_position(eng->pool, idx[i], pos);
                }
            }
        } else {
            /* count <= 1: exakt mittig (kein Sprung). */
            for (i = 0; i < count; i++)
                pl_voice_pool_set_pan_position(eng->pool, idx[i], 0.0f);
        }
    }
}

/* ------------------------------------------------------------------------- */
/*                              Lifecycle                                    */
/* ------------------------------------------------------------------------- */

PL_PolyEngine* pl_poly_engine_create(void)
{
    PL_PolyEngine* eng = (PL_PolyEngine*)calloc(1, sizeof(PL_PolyEngine));

    if (eng == NULL)
        return NULL;

    eng->pool = pl_voice_pool_create();
    if (eng->pool == NULL) {
        free(eng);
        return NULL;
    }

    eng->mix = pl_mix_create();
    if (eng->mix == NULL) {
        pl_voice_pool_destroy(&eng->pool);
        free(eng);
        return NULL;
    }

    eng->humanize = pl_humanize_create();
    if (eng->humanize == NULL) {
        pl_mix_destroy(&eng->mix);
        pl_voice_pool_destroy(&eng->pool);
        free(eng);
        return NULL;
    }

    eng->tb = pl_transient_bypass_create(48000.0, PL_POLY_FRAME_SIZE);
    if (eng->tb == NULL) {
        pl_humanize_destroy(&eng->humanize);
        pl_mix_destroy(&eng->mix);
        pl_voice_pool_destroy(&eng->pool);
        free(eng);
        return NULL;
    }
    PL_ATOMIC_STORE_RLX(&eng->tbEnabled, 1);

    eng->sampleRate = 48000.0;
    eng->nChannels = 1;
    eng->prepared = 0;
    /* Nur Fallback fuer den nicht initialisierten Zustand: der Produktivpfad
     * setzt FFT/Oversampling ueber pl_poly_engine_set_fft_size() aus den
     * Parametern (WP-26/S5b); PL_POLY_FFT_SIZE/OSAMP sind kein fester Wert. */
    eng->fftSize = PL_POLY_FFT_SIZE;
    eng->osamp = PL_POLY_OSAMP;
    eng->psyncWindowMs = 40;
    eng->multiResShortFft = PL_MULTIRES_SHORT_AUTO;
    /* WP-96: Detector Sync aus (0 ms = exakter Bypass); Ring erst in prepare.
     * WP-96b: Direkt genutzte Engines (Tests) sind standardmaessig fuer den
     * Modus freigegeben; PL_Instance/PL_PolySwap setzen den Wert explizit. */
    eng->detectorSyncMs = 0.0f;
    eng->detectorSyncMode = PL_POLY_SYNC_OFF;
    eng->detectorSyncAutoMs = 0.0f;
    eng->syncActiveForMode = 1;
    eng->syncDelaySamples = 0;
    eng->syncRing = NULL;
    eng->syncRingLen = 0;
    eng->syncRingMask = 0;
    eng->syncWritePos = 0;
    PL_ATOMIC_STORE_RLX(&eng->wetAttackSwellMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->detectorDriven, 0);
    eng->swellPos = 1.0;
    eng->swellInFast = 0.0;
    eng->swellInSlow = 0.0;
    eng->swellFastCoef = 0.0;
    eng->swellSlowCoef = 0.0;
    eng->swellPluckLeft = 0;
    eng->swellFlushLeft = 0;
    eng->swellPrevVoiced = 0;
    eng->swellGotOnset = 0;
    PL_ATOMIC_STORE_RLX(&eng->multiResSplitHz, PL_MULTIRES_DEFAULT_SPLIT_HZ);
    PL_ATOMIC_STORE_RLX(&eng->mixMode, PL_MIX_SUM_1_OVER_N);
    PL_ATOMIC_STORE_RLX(&eng->dryWet, 1.0f);
    PL_ATOMIC_STORE_RLX(&eng->spread, 0.0f);
    eng->harmonyPanActive = 0;
    PL_ATOMIC_STORE_RLX(&eng->unisonMode, PL_UNISON_OFF);
    PL_ATOMIC_STORE_RLX(&eng->unisonMonoMode, 0);
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            eng->harmonyPan[v] = 0.0f;
            eng->humPrevHarmonyNote[v] = -1;
            eng->humPrevHarmonyActive[v] = 0;
        }
    }
    /* WP-82/WP-99c: Defaults exakt aus dem Parameter-Deskriptor (amount = 0
     * haelt den Audio-Pfad bit-identisch; Retrigger 0 ms = Off). */
    PL_ATOMIC_STORE_RLX(&eng->humAmount, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->humTimingMs, 12.0f);
    PL_ATOMIC_STORE_RLX(&eng->humDetuneCents, 10.0f);
    PL_ATOMIC_STORE_RLX(&eng->humScoop, 0.35f);
    PL_ATOMIC_STORE_RLX(&eng->humDynamics, 0.30f);
    PL_ATOMIC_STORE_RLX(&eng->humFormantSpreadPct, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->humRetriggerMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->humVoiceCharPct, 0.0f);
    eng->humUnvoicedMs = 0.0f;
    eng->humWasVoiced = 0;
    PL_ATOMIC_STORE_RLX(&eng->refMode, PL_POLY_REF_SNAP_TO_NOTE);
    PL_ATOMIC_STORE_RLX(&eng->pitchSnapPct, 100.0f);
    PL_ATOMIC_STORE_RLX(&eng->pitchPullSec, 0.0f);
    eng->snapRefMidi = -1;
    eng->snapRefInit = 0;
    eng->snapCandMidi = -1;
    eng->snapCandHoldMs = 0.0f;
    eng->snapUnvoicedMs = 0.0f;
    eng->snapOnsetPending = 0;
    eng->snapSlowDrift = 0.0;
    eng->snapKeptDev = 0.0;
    PL_ATOMIC_STORE_RLX(&eng->uiBbHarmRms, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiBbPercRms, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiAgcGain, 1.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiTbEnvPeak, 0.0f);
    eng->a4 = 440.0f;
    eng->fixedReferenceNote = 69;   /* A4 */
    eng->wsolaResyncSamples = PL_POLY_WSOLA_RESYNC_SAMPLES;
    eng->wsolaResyncMatchFrames = PL_POLY_WSOLA_RESYNC_MATCH_FRAMES;
    eng->detF0 = 0.0f;
    eng->prevDetF0 = 0.0f;          /* WP-100b */
    eng->detVoiced = 0;
    eng->heldDetF0 = 0.0f;
    eng->heldDetValid = 0;
    eng->detOctPend = 0;
    eng->unvoicedRun = 0;
    eng->attackSnap = 0;
    eng->periodSnap = 0;
    eng->glideMs = 80.0f;
    eng->phaseLock = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT;
    eng->formantMode = SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    eng->formantModel = 0;
    eng->formantShift = 1.0;
    eng->formantMix   = 1.0;
    eng->lpcOrder     = PL_LPC_ORDER;
    PL_ATOMIC_STORE_RLX(&eng->pitchOffsetSemis, 0.0f);
    /* WP-92: Defaults = Bypass (0 dB) und Portamento Off. */
    PL_ATOMIC_STORE_RLX(&eng->choirBassDb, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->choirAirDb, 0.0f);
    eng->portamentoMode = PL_PORTAMENTO_OFF;
    PL_ATOMIC_STORE_RLX(&eng->velocityDepth, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->modDepthCents, 50.0f);
    PL_ATOMIC_STORE_RLX(&eng->aftertouchMode, PL_AFTERTOUCH_OFF);
    PL_ATOMIC_STORE_RLX(&eng->modWheelTarget, 0.0f);
    eng->modWheelCur = 0.0f;
    PL_ATOMIC_STORE_RLX(&eng->envAttackMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->envDecayMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->envSustainPct, 100.0f);
    PL_ATOMIC_STORE_RLX(&eng->envReleaseMs, 20.0f);
    PL_ATOMIC_STORE_RLX(&eng->harmonyEnvEnabled, 0);
    eng->dryOverride = NULL;
    eng->dryOverrideLen = 0;
    eng->tbDryRmsSq = 0.0f;
    eng->tbWetRmsSq = 0.0f;
    eng->tbGainCur  = 1.0f;
    eng->tbRmsCoef  = 0.0f;
    eng->tbGainCoef = 0.0f;
    eng->tbRmsPrimed = 0;
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            eng->frameFactor[v] = 1.0f;
            eng->wsolaMatchFrames[v] = 0;
            eng->wsolaResyncLeader[v] = -1;
            eng->wsolaResyncPos[v] = 0;
            eng->wsolaLeaderValid[v] = 0;
            memset(eng->wsolaLeaderBuf[v], 0,
                   sizeof(eng->wsolaLeaderBuf[v]));
        }
    }
    reset_vibrato_lfo(eng);
    /* WP-46 Schritt 2: neutral = Gate weiterhin aus den Stimmen ableiten. */
    PL_ATOMIC_STORE_RLX(&eng->gateOverride, PL_POLY_GATE_NEUTRAL);
    PL_ATOMIC_STORE_RLX(&eng->ctrProcessed, 0ull);
    PL_ATOMIC_STORE_RLX(&eng->ctrSkipped, 0ull);
    PL_ATOMIC_STORE_RLX(&eng->ctrPrimeBlocks, 0ull);
    PL_ATOMIC_STORE_RLX(&eng->ctrFrames, 0ull);
    eng->agcGain = 1.0f;
    /* Default wie bisher: 100 % Wet. PL_Mix startet intern bei 0 %; der
     * Engine-Default setzt das Ziel (Snap erfolgt beim ersten reset). */
    pl_mix_set_dry_wet(eng->mix, 1.0f);
    return eng;
}

void pl_poly_engine_destroy(PL_PolyEngine** eng)
{
    if (eng == NULL || *eng == NULL)
        return;
    if ((*eng)->pool != NULL)
        pl_voice_pool_destroy(&(*eng)->pool);
    if ((*eng)->mix != NULL)
        pl_mix_destroy(&(*eng)->mix);
    if ((*eng)->humanize != NULL)
        pl_humanize_destroy(&(*eng)->humanize);
    if ((*eng)->tb != NULL)
        pl_transient_bypass_destroy(&(*eng)->tb);
    if ((*eng)->bbSep != NULL)
        pl_beatbox_sep_destroy(&(*eng)->bbSep);
    free((*eng)->bbPercRing);
    free((*eng)->syncRing);
    free((*eng)->lpcLookRing);
    free(*eng);
    *eng = NULL;
}

void pl_poly_engine_prepare(PL_PolyEngine* eng, double sampleRate,
                            int nChannels, int maxBlock)
{
    if (eng == NULL)
        return;

    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_MAX_CHANNELS) nChannels = PL_MAX_CHANNELS;
    eng->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    eng->nChannels = nChannels;
    eng->prevFramePeak = 0.0f;
    /* Audit D6: WSOLA-Resync-Zeiten mit der Samplerate skalieren
     * (48 kHz -> exakt 512 Samples / 15 Frames). */
    eng->wsolaResyncSamples = (int)llround(
        (double)PL_POLY_WSOLA_RESYNC_SAMPLES
        * (eng->sampleRate / 48000.0));
    if (eng->wsolaResyncSamples < 64)
        eng->wsolaResyncSamples = 64;
    eng->wsolaResyncMatchFrames = (int)llround(
        (double)PL_POLY_WSOLA_RESYNC_MATCH_FRAMES
        * (eng->sampleRate / 48000.0));
    if (eng->wsolaResyncMatchFrames < 1)
        eng->wsolaResyncMatchFrames = 1;

    /* AGC-Koeffizienten: 20 ms Aktivitaets-Gate, 80 ms RMS-Folger, 150 ms Gain. */
    eng->agcFastCoef = (float)(1.0 - exp(-1.0 / (0.020 * eng->sampleRate)));
    eng->agcRmsCoef  = (float)(1.0 - exp(-1.0 / (0.080 * eng->sampleRate)));
    eng->agcCoef     = (float)(1.0 - exp(-1.0 / (0.150 * eng->sampleRate)));
    /* WP-112: Transient-Bypass-Pegelnachfuehrung (60 ms RMS / 30 ms Gain). */
    eng->tbRmsCoef  = (float)(1.0 - exp(-1.0 / (0.060 * eng->sampleRate)));
    eng->tbGainCoef = (float)(1.0 - exp(-1.0 / (0.030 * eng->sampleRate)));
    eng->tbDryRmsSq  = 0.0f;
    eng->tbWetRmsSq  = 0.0f;
    eng->tbGainCur   = 1.0f;
    eng->tbRmsPrimed = 0;

    /* WP-96 Teil A: syncRing EINMAL vorallokieren (Allokation nur hier).
     * Laenge = naechste Zweierpotenz >= ceil(80 ms * sr) + Reserve. Damit ist
     * die maximal moegliche Zusatzverzoegerung immer im Ring abbildbar. */
    if (eng->syncRing != NULL) {
        free(eng->syncRing);
        eng->syncRing = NULL;
    }
    {
        const int need = (int)ceil((double)PL_POLY_SYNC_MAX_MS * 0.001
                                   * eng->sampleRate) + 16;
        const int len = poly_next_pow2(need);
        eng->syncRing = (float*)calloc((size_t)len, sizeof(float));
        if (eng->syncRing != NULL) {
            eng->syncRingLen = len;
            eng->syncRingMask = len - 1;
        } else {
            eng->syncRingLen = 0;
            eng->syncRingMask = 0;
        }
    }
    /* WP-111: Lookahead-Ring nur auf den vier LPC-Motoren allokieren.
     * Reihenfolge VOR syncDelaySamples/Mix, damit poly_base_latency() die
     * Lookahead-Zusatzlatenz bereits enthaelt. */
    if (eng->lpcLookRing != NULL) {
        free(eng->lpcLookRing);
        eng->lpcLookRing = NULL;
    }
    eng->lpcLookSamples = (eng->formantLookahead != 0
                           && eng->motor != PL_VOICE_MOTOR_VOCODER)
        ? pl_lpc_lookahead_samples(eng->sampleRate) : 0;
    if (eng->lpcLookSamples > 0) {
        eng->lpcLookRing = (float*)calloc((size_t)PL_POLY_LPC_LOOK_RING,
                                          sizeof(float));
        if (eng->lpcLookRing == NULL)
            eng->lpcLookSamples = 0;
    }
    eng->lpcLookPos = 0;
    eng->syncWritePos = 0;
    eng->syncDelaySamples = poly_sync_delay_samples(eng);

    /* WP-96 Teil B: Huellkurven-Koeffizienten (5 ms schnell / 50 ms langsam)
     * fuer die Pluck-Erkennung; Zustand startet offen (1.0). */
    eng->swellFastCoef = 1.0 - exp(-1.0 / (0.005 * eng->sampleRate));
    eng->swellSlowCoef = 1.0 - exp(-1.0 / (0.050 * eng->sampleRate));
    eng->swellPos = 1.0;
    eng->swellInFast = 0.0;
    eng->swellInSlow = 0.0;
    eng->swellPluckLeft = 0;
    eng->swellFlushLeft = 0;
    eng->swellPrevVoiced = 0;
    eng->swellGotOnset = 0;

    /* Dry/Wet-Mischung (Dry-Ring, Wet-Gate, Limiter) auf die TATSAECHLICHE
       Wet-Gruppenlaufzeit (= gemeldete Latenz der konfigurierten FFT) auslegen.
       Die Latenz kommt ausschliesslich aus pl_latency_samples(); Allokation
       findet nur hier (Message-Thread) statt. */
    if (eng->mix != NULL)
        pl_mix_prepare(eng->mix, eng->sampleRate, nChannels, maxBlock,
                       poly_latency(eng));
    if (eng->mix != NULL)
        pl_mix_set_dry_wet(eng->mix, PL_ATOMIC_LOAD_RLX(&eng->dryWet));
    /* WP-92: Choir-Tone-Ziele erben (0 dB = exakter Bypass). */
    if (eng->mix != NULL) {
        pl_mix_set_choir_bass_db(eng->mix,
                                 PL_ATOMIC_LOAD_RLX(&eng->choirBassDb));
        pl_mix_set_choir_air_db(eng->mix,
                                PL_ATOMIC_LOAD_RLX(&eng->choirAirDb));
    }
    if (eng->tb != NULL) {
        pl_transient_bypass_prepare(eng->tb, eng->sampleRate,
                                    PL_POLY_FRAME_SIZE);
        pl_transient_bypass_set_enabled(eng->tb,
                                        PL_ATOMIC_LOAD_RLX(&eng->tbEnabled));
    }

    /* Paket G/H: Beatbox-Separator nur vorallokieren, wenn beatboxBypass
     * (Modus) != 0. Bei 0: 0 Speicher, 0 CPU, 0 ms Extra-Latenz. Modus 1
     * (Nativ) und 2..M (NN) teilen sich denselben Puffer; der Wechsel ist
     * nur ein Index/Zeiger im Separator. */
    if (eng->bbSep != NULL)
        pl_beatbox_sep_destroy(&eng->bbSep);
    if (eng->beatboxBypass != 0) {
        int maxDelay, size;
        eng->bbSep = pl_beatbox_sep_create(eng->sampleRate, PL_POLY_FRAME_SIZE);
        if (eng->bbSep != NULL)
            pl_beatbox_sep_set_mode(eng->bbSep, eng->beatboxBypass);
        maxDelay = poly_motor_delay(eng) + eng->lpcLookSamples
                 + PL_POLY_FRAME_SIZE + 64;
        if (maxDelay < PL_BB_PERC_RING_MIN)
            maxDelay = PL_BB_PERC_RING_MIN;
        size = poly_next_pow2(maxDelay);
        if (eng->bbPercRing == NULL || size > eng->bbPercRingSize) {
            float* nr = (float*)calloc((size_t)size, sizeof(float));
            if (nr != NULL) {
                free(eng->bbPercRing);
                eng->bbPercRing = nr;
                eng->bbPercRingSize = size;
                eng->bbPercRingMask = size - 1;
            }
        }
    } else {
        free(eng->bbPercRing);
        eng->bbPercRing = NULL;
        eng->bbPercRingSize = 0;
        eng->bbPercRingMask = 0;
    }

    /* Engines vorallokieren (Nicht-Audio-Thread). Konfiguration vor dem
       Aufbau an den Pool weiterreichen. */
    pl_voice_pool_set_engine_config(eng->pool, eng->fftSize, eng->osamp);
    pl_voice_pool_set_motor(eng->pool, eng->motor);
    pl_voice_pool_set_psync_window_ms(eng->pool, eng->psyncWindowMs);
    pl_voice_pool_set_multires_short_fft(eng->pool, eng->multiResShortFft);
    pl_voice_pool_set_multires_split_hz(eng->pool,
                                        PL_ATOMIC_LOAD_RLX(&eng->multiResSplitHz));
    /* WP-111: Lookahead-Flag vor dem Pool-Aufbau spiegeln. */
    pl_voice_pool_set_formant_lookahead(eng->pool, eng->formantLookahead);
    pl_voice_pool_prepare(eng->pool, eng->sampleRate, nChannels);
    pl_voice_pool_set_env_adsr(eng->pool,
        PL_ATOMIC_LOAD_RLX(&eng->envAttackMs),
        PL_ATOMIC_LOAD_RLX(&eng->envDecayMs),
        PL_ATOMIC_LOAD_RLX(&eng->envSustainPct),
        PL_ATOMIC_LOAD_RLX(&eng->envReleaseMs));
    pl_voice_pool_set_harmony_env_enabled(eng->pool,
        PL_ATOMIC_LOAD_RLX(&eng->harmonyEnvEnabled));
    eng->dryOverride = NULL;
    eng->dryOverrideLen = 0;
    /* WP-82: Delay-Lines vorallokieren (Allokation nur hier). */
    if (eng->humanize != NULL)
        (void)pl_humanize_prepare(eng->humanize, eng->sampleRate);
    pl_voice_pool_set_spread(eng->pool, PL_ATOMIC_LOAD_RLX(&eng->spread));
    /* WP-100: Unison-Spiegel an den vorbereiteten Pool vererben. */
    pl_voice_pool_set_unison_mode(eng->pool,
                                  PL_ATOMIC_LOAD_RLX(&eng->unisonMode));
    pl_voice_pool_set_glide_ms(eng->pool, eng->glideMs);
    /* WP-92: Portamento-Modus an den vorbereiteten Pool vererben. */
    pl_voice_pool_set_portamento_mode(eng->pool, eng->portamentoMode);
    /* WP-45: frisch gebaute Stimmen-Engines erben den Phase-Lock-Modus. */
    pl_voice_pool_set_phase_lock_mode(eng->pool, eng->phaseLock);
    /* WP-60: Formant-Betriebsart ebenfalls vererben. */
    pl_voice_pool_set_formant_mode(eng->pool, eng->formantMode);
    /* Paket H: Formant-Modell ebenfalls vererben. */
    pl_voice_pool_set_formant_model(eng->pool, eng->formantModel);
    /* WP-62: Formant-Shift-Ratio ebenfalls vererben. */
    pl_voice_pool_set_formant_shift(eng->pool, eng->formantShift);
    /* WP-70a: Praegestaerke ebenfalls vererben. */
    pl_voice_pool_set_formant_mix(eng->pool, eng->formantMix);
    /* WP-62-Rest: LPC-Ordnung ebenfalls vererben. */
    pl_voice_pool_set_lpc_order(eng->pool, eng->lpcOrder);
    /* Paket M: Expressivitaet vererben. */
    pl_voice_pool_set_velocity_depth(eng->pool,
                                     PL_ATOMIC_LOAD_RLX(&eng->velocityDepth));
    pl_voice_pool_set_aftertouch_mode(eng->pool,
                                      PL_ATOMIC_LOAD_RLX(&eng->aftertouchMode));
    /* WP-110: Residual-Shaper je Stimme mit Samplerate/Slot konfigurieren. */
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            pl_voice_char_prepare(&eng->voiceChar[v], v, eng->sampleRate);
            eng->voiceCharWasActive[v] = 0;
        }
    }

    pl_poly_engine_reset(eng);
    eng->prepared = 1;
}

void pl_poly_engine_reset(PL_PolyEngine* eng)
{
    if (eng == NULL)
        return;
    pl_voice_pool_reset(eng->pool);
    if (eng->humanize != NULL)
        pl_humanize_reset(eng->humanize);
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            pl_voice_char_reset(&eng->voiceChar[v]);
            eng->voiceCharWasActive[v] = 0;
        }
    }
    /* WP-99c: Retrigger-Pausenmessung bei jedem Audio-Neustart zuruecksetzen. */
    eng->humUnvoicedMs = 0.0f;
    eng->humWasVoiced = 0;
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            eng->humPrevHarmonyNote[v] = -1;
            eng->humPrevHarmonyActive[v] = 0;
        }
    }
    memset(eng->inFIFO, 0, sizeof(eng->inFIFO));
    memset(eng->voiceFrame, 0, sizeof(eng->voiceFrame));
    eng->fifoIdx = 0;
    eng->prevFramePeak = 0.0f;
    /* WP-100b: Nur der Block-Vergleichswert wird verworfen; f0/voiced selbst
     * bleiben ueber einen Reset erhalten (Audio-Neustart, kein neuer
     * Analyse-Bezug). */
    eng->prevDetF0 = 0.0f;
    /* WP-118: Pitch-Snap/Pull-Tracker neu verankern (Audio-Neustart). */
    eng->snapRefMidi = -1;
    eng->snapRefInit = 0;
    eng->snapCandMidi = -1;
    eng->snapCandHoldMs = 0.0f;
    eng->snapUnvoicedMs = 0.0f;
    eng->snapOnsetPending = 0;
    eng->snapSlowDrift = 0.0;
    eng->snapKeptDev = 0.0;
    /* Der Detection-Zustand (f0/voiced) bleibt ueber einen Reset erhalten:
       Reset ist ein Audio-Neustart, kein neuer Analyse-Bezug. */
    eng->agcGain = 1.0f;
    eng->inRmsSlow = 0.0f;
    eng->wetRmsSlow = 0.0f;
    eng->inRmsFast = 0.0f;
    eng->wetRmsFast = 0.0f;
    eng->agcHoldLeft = 0;
    eng->agcWasActive = 0;
    memset(eng->tbRaw, 0, sizeof(eng->tbRaw));
    memset(eng->tbEnv, 0, sizeof(eng->tbEnv));
    eng->tbActive = 0;
    eng->tbDryRmsSq = 0.0f;
    eng->tbWetRmsSq = 0.0f;
    eng->tbGainCur  = 1.0f;
    eng->tbRmsPrimed = 0;
    eng->periodSnap = 0;
    /* Paket F.1a: Hardware-Mod-Wheel (CC1) ueber Audio-Resets/Transport-Neustarts
     * hinweg bewahren; modWheelCur springt ohne Verzoegerung auf das aktuelle Ziel. */
    eng->modWheelCur = PL_ATOMIC_LOAD_RLX(&eng->modWheelTarget);
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            eng->frameFactor[v] = 1.0f;
            eng->wsolaMatchFrames[v] = 0;
            eng->wsolaResyncLeader[v] = -1;
            eng->wsolaResyncPos[v] = 0;
            eng->wsolaLeaderValid[v] = 0;
            memset(eng->wsolaLeaderBuf[v], 0,
                   sizeof(eng->wsolaLeaderBuf[v]));
        }
    }
    reset_vibrato_lfo(eng);
    /* PL_Mix: Ring/Gate/Limiter zuruecksetzen; die Wet-Glaettung springt dabei
       auf das aktuelle dryWet-Ziel (kein Start-Glide). */
    if (eng->mix != NULL)
        pl_mix_reset(eng->mix);
    if (eng->tb != NULL)
        pl_transient_bypass_reset(eng->tb);
    if (eng->bbSep != NULL)
        pl_beatbox_sep_reset(eng->bbSep);
    if (eng->bbPercRing != NULL && eng->bbPercRingSize > 0)
        memset(eng->bbPercRing, 0,
               (size_t)eng->bbPercRingSize * sizeof(float));
    eng->bbPercWritePos = 0;
    /* WP-96: Sync-Ring und Swell-Huellkurve auf definierten Start setzen. */
    if (eng->syncRing != NULL && eng->syncRingLen > 0)
        memset(eng->syncRing, 0, (size_t)eng->syncRingLen * sizeof(float));
    eng->syncWritePos = 0;
    /* WP-111: Lookahead-Ring und Frame-Puffer auf Null. */
    if (eng->lpcLookRing != NULL)
        memset(eng->lpcLookRing, 0,
               (size_t)PL_POLY_LPC_LOOK_RING * sizeof(float));
    eng->lpcLookPos = 0;
    memset(eng->lpcLookAudio, 0, sizeof(eng->lpcLookAudio));
    eng->swellPos = 1.0;
    eng->swellInFast = 0.0;
    eng->swellInSlow = 0.0;
    eng->swellPluckLeft = 0;
    eng->swellFlushLeft = 0;
    eng->swellPrevVoiced = 0;
    eng->swellGotOnset = 0;
    memset(eng->bbHarm, 0, sizeof(eng->bbHarm));
    memset(eng->bbPerc, 0, sizeof(eng->bbPerc));
    memset(eng->bbPercFrame, 0, sizeof(eng->bbPercFrame));
    eng->lastWetRms = 0.0f;
    PL_ATOMIC_STORE_RLX(&eng->uiBbHarmRms, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiBbPercRms, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiAgcGain, 1.0f);
    PL_ATOMIC_STORE_RLX(&eng->uiTbEnvPeak, 0.0f);
    eng->dryOverride = NULL;
    eng->dryOverrideLen = 0;
}

/* ------------------------------------------------------------------------- */
/*                              Parameter                                    */
/* ------------------------------------------------------------------------- */

void pl_poly_engine_set_max_voices(PL_PolyEngine* eng, int maxVoices)
{
    if (eng != NULL)
        pl_voice_pool_set_max_voices(eng->pool, maxVoices);
}

void pl_poly_engine_set_mix_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    PL_ATOMIC_STORE_RLX(&eng->mixMode, mode);
}

void pl_poly_engine_set_dry_wet(PL_PolyEngine* eng, float wet01)
{
    if (eng == NULL)
        return;
    if (wet01 < 0.0f) wet01 = 0.0f;
    if (wet01 > 1.0f) wet01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&eng->dryWet, wet01);
    /* Zentrale Mischung (WP-26/S5b): die Engine-eigene Mischung entfaellt,
     * PL_Mix uebernimmt Dry/Wet (thread-safe, nur atomares Ziel). */
    if (eng->mix != NULL)
        pl_mix_set_dry_wet(eng->mix, wet01);
}

void pl_poly_engine_set_spread(PL_PolyEngine* eng, float spread01)
{
    if (eng == NULL)
        return;
    if (spread01 < 0.0f) spread01 = 0.0f;
    if (spread01 > 1.0f) spread01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&eng->spread, spread01);
    pl_voice_pool_set_spread(eng->pool, spread01);
}

void pl_poly_engine_set_reference(PL_PolyEngine* eng, int refMode)
{
    if (eng != NULL)
        PL_ATOMIC_STORE_RLX(&eng->refMode, refMode);
}

/* WP-118: Unified Pitch Snap (0..100 %) / Pitch Pull (0..4 s). Clamp und
 * Non-finite-Fallback; atomar, allokations-/lockfrei. */
void pl_poly_engine_set_pitch_snap(PL_PolyEngine* eng, float snapPct)
{
    if (eng == NULL)
        return;
    if (!isfinite(snapPct))
        snapPct = 100.0f;
    if (snapPct < 0.0f) snapPct = 0.0f;
    if (snapPct > 100.0f) snapPct = 100.0f;
    PL_ATOMIC_STORE_RLX(&eng->pitchSnapPct, snapPct);
}

float pl_poly_engine_get_pitch_snap(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->pitchSnapPct) : 100.0f;
}

void pl_poly_engine_set_pitch_pull(PL_PolyEngine* eng, float pullSec)
{
    if (eng == NULL)
        return;
    if (!isfinite(pullSec))
        pullSec = 0.0f;
    if (pullSec < 0.0f) pullSec = 0.0f;
    if (pullSec > 4.0f) pullSec = 4.0f;
    PL_ATOMIC_STORE_RLX(&eng->pitchPullSec, pullSec);
}

float pl_poly_engine_get_pitch_pull(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->pitchPullSec) : 0.0f;
}

void pl_poly_engine_set_a4(PL_PolyEngine* eng, float a4Hz)
{
    if (eng != NULL && a4Hz > 0.0f)
        eng->a4 = a4Hz;
}

void pl_poly_engine_set_fixed_reference_note(PL_PolyEngine* eng, int note)
{
    if (eng == NULL)
        return;
    if (note < 0)   note = 0;
    if (note > 127) note = 127;
    eng->fixedReferenceNote = note;
}

void pl_poly_engine_set_detected_f0_ex(PL_PolyEngine* eng, float f0,
                                       int voiced, int onset)
{
    if (eng == NULL)
        return;

    eng->detSeen = 1;

    /* WP-96 Teil B: Uebergaenge fuer die Wet-Attack-Swell-Huellkurve
     * beobachten (nur Zustandsbits, keine Audio-Arithmetik hier).
     *  - Rueckkehr zu voiced: 12-ms-Grain-Flush (verdeckt WSOLA-Kornwechsel).
     *  - expliziter Onset: Pluck-Hold vorbereiten und den Flush setzen;
     *    `swellGotOnset` unterdrueckt die Pluck-Erkennung im selben Block. */
    {
        const int vNow = (voiced && isfinite(f0) && f0 > 0.0f) ? 1 : 0;
        if (vNow) {
            if (eng->swellPrevVoiced == 0)
                eng->swellFlushLeft = (int)(0.012 * eng->sampleRate);
            if (onset != 0) {
                eng->swellPluckLeft = 0;
                eng->swellFlushLeft = (int)(0.012 * eng->sampleRate);
                eng->swellGotOnset = 1;
            }
        }
        eng->swellPrevVoiced = vNow;
    }

    /* Unvoiced / ungueltig: letzten Zustand halten (kein Clamp-Faktor).
     * Nach einer echten Pause (genug unvoiced-Frames) verfaellt die gemerkte
     * Tonhoehe, damit der naechste Attack nicht gegen eine veraltete
     * Vor-Pausen-Tonhoehe geprueft wird (Fix: Attack-Bug bei Oktavsprung). */
    if (!voiced || !isfinite(f0) || f0 <= 0.0f) {
        eng->unvoicedRun++;
        if (eng->unvoicedRun >= PL_POLY_UNVOICED_RESET_FRAMES) {
            eng->heldDetValid = 0;
            eng->heldDetF0 = 0.0f;
        }
        eng->detVoiced = 0;
        eng->detF0 = 0.0f;
        eng->detOctPend = 0;
        eng->periodSnap = 0;
        return;
    }

    /* Voiced: laufende Pause ist beendet. */
    eng->unvoicedRun = 0;

    if (onset != 0) {
        /* WP-118: Onset verankert den Pitch-Snap-Tracker beim naechsten Block. */
        eng->snapOnsetPending = 1;
        /* Expliziter Attack-/Pluck-Onset vom Detektor: Oktavschutz umgehen
         * und sowohl Faktor als auch PSOLA-Periode sofort snappen.
         * WP-99e: Die frueheren WP-82/WP-82b-Humanize-Trigger sind hier
         * ENTFERNT. Sie ignorierten `humRetriggerMs` und loesten bei jedem
         * gesungenen Attack einen Onset-Scoop aus, obwohl
         * "Attack Retrigger = Off" gewaehlt war. Humanize-Trigger entstehen
         * jetzt ausschliesslich bei MIDI-Note-On, Harmonie-Zielwechsel und
         * (bei humRetriggerMs > 0.5f) im universellen Retrigger-Pfad. */
        eng->detOctPend = 0;
        eng->attackSnap = 1;
        eng->periodSnap = 1;
    } else {
        /* Oktav-/Ausreisser-Schutz: Sprung > ~1 Oktave erst nach mehreren
         * Frames uebernehmen. Ein einzelner Falsch-Frame aendert den Faktor so
         * nicht (A4-Kriterium). */
        if (eng->heldDetValid && eng->heldDetF0 > 0.0f) {
            double semis = 12.0 * log2((double)f0 / (double)eng->heldDetF0);
            if (fabs(semis) > (double)PL_POLY_OCTAVE_JUMP_SEMIS) {
                eng->detOctPend++;
                if (eng->detOctPend < PL_POLY_JUMP_CONFIRM_FRAMES) {
                    return; /* verwerfen, bisherige f0 bleibt aktiv */
                }
            }
        }

        /* Uebergang unvoiced -> voiced (Attack): naechster Block setzt die
         * Faktoren und die PSOLA-Periode sofort (Snap). */
        if (!eng->detVoiced) {
            eng->attackSnap = 1;
            eng->periodSnap = 1;
        }
    }

    eng->heldDetF0 = f0;
    eng->heldDetValid = 1;
    eng->detOctPend = 0;
    eng->detF0 = f0;
    eng->detVoiced = 1;
}

void pl_poly_engine_set_detected_f0(PL_PolyEngine* eng, float f0, int voiced)
{
    pl_poly_engine_set_detected_f0_ex(eng, f0, voiced, 0);
}

void pl_poly_engine_set_glide_ms(PL_PolyEngine* eng, float ms)
{
    if (eng == NULL)
        return;
    eng->glideMs = ms;
    pl_voice_pool_set_glide_ms(eng->pool, ms);
}

/* WP-92: Choir Tone. Nur Spiegel + Weitergabe an PL_Mix (thread-safe). */
void pl_poly_engine_set_choir_bass_db(PL_PolyEngine* eng, float db)
{
    if (eng == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    PL_ATOMIC_STORE_RLX(&eng->choirBassDb, db);
    if (eng->mix != NULL)
        pl_mix_set_choir_bass_db(eng->mix, db);
}

void pl_poly_engine_set_choir_air_db(PL_PolyEngine* eng, float db)
{
    if (eng == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    PL_ATOMIC_STORE_RLX(&eng->choirAirDb, db);
    if (eng->mix != NULL)
        pl_mix_set_choir_air_db(eng->mix, db);
}

void pl_poly_engine_set_portamento_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < PL_PORTAMENTO_OFF)    mode = PL_PORTAMENTO_OFF;
    if (mode > PL_PORTAMENTO_ALWAYS) mode = PL_PORTAMENTO_ALWAYS;
    eng->portamentoMode = mode;
    if (eng->pool != NULL)
        pl_voice_pool_set_portamento_mode(eng->pool, mode);
}

int pl_poly_engine_get_portamento_mode(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->portamentoMode : PL_PORTAMENTO_OFF;
}

/* WP-100: Unison-Betriebsart spiegeln und an den Voice-Pool weiterreichen.
 * Clamp auf PL_UNISON_OFF..PL_UNISON_MAX; keine Allokation, kein Lock. */
void pl_poly_engine_set_unison_mode(PL_PolyEngine* eng, int mode, int monoMode)
{
    if (eng == NULL)
        return;
    if (mode < PL_UNISON_OFF) mode = PL_UNISON_OFF;
    if (mode > PL_UNISON_MAX) mode = PL_UNISON_MAX;
    PL_ATOMIC_STORE_RLX(&eng->unisonMode, mode);
    PL_ATOMIC_STORE_RLX(&eng->unisonMonoMode, (monoMode != 0) ? 1 : 0);
    pl_voice_pool_set_unison_mode(eng->pool, mode);
}

int pl_poly_engine_get_unison_mode(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->unisonMode)
                         : PL_UNISON_OFF;
}

void pl_poly_engine_reconcile_unison_now(PL_PolyEngine* eng)
{
    uint16_t trigMask;
    int hv;
    if (eng == NULL || eng->pool == NULL)
        return;
    trigMask = pl_voice_pool_reconcile_unison(
        eng->pool, 0.0f,
        PL_ATOMIC_LOAD_RLX(&eng->unisonMonoMode), 1);
    if (trigMask != 0u && eng->humanize != NULL) {
        for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES && hv < PL_MAX_VOICES; ++hv)
            if (trigMask & (uint16_t)(1u << hv))
                pl_humanize_trigger_voice(eng->humanize, hv);
    }
}

int pl_poly_engine_voice_is_clone(const PL_PolyEngine* eng, int v)
{
    const PL_Voice* vo;
    if (eng == NULL || eng->pool == NULL || v < 0 || v >= PL_MAX_VOICES)
        return 0;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->isClone : 0;
}

void pl_poly_engine_set_phase_lock_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    eng->phaseLock = mode;
    pl_voice_pool_set_phase_lock_mode(eng->pool, eng->phaseLock);
}

void pl_poly_engine_set_formant_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;
    eng->formantMode = mode;
    pl_voice_pool_set_formant_mode(eng->pool, eng->formantMode);
}

void pl_poly_engine_set_formant_lookahead(PL_PolyEngine* eng, int enabled)
{
    if (eng == NULL)
        return;
    eng->formantLookahead = enabled ? 1 : 0;
}

int pl_poly_engine_get_formant_lookahead(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->formantLookahead : 0;
}

void pl_poly_engine_set_formant_model(PL_PolyEngine* eng, int modelIndex)
{
    if (eng == NULL)
        return;
    if (modelIndex < 0)
        modelIndex = 0;
    eng->formantModel = modelIndex;
    pl_voice_pool_set_formant_model(eng->pool, modelIndex);
}

int pl_poly_engine_get_formant_model(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->formantModel : 0;
}

/* WP-62: Formant-Shift-Ratio 0..1 (1.0 = Huelle bleibt, 0.0 = wandert mit). */
void pl_poly_engine_set_formant_shift(PL_PolyEngine* eng, double ratio)
{
    if (eng == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    eng->formantShift = ratio;
    pl_voice_pool_set_formant_shift(eng->pool, eng->formantShift);
}

/* WP-70a: Praegestaerke der Formant-Stufe 0..1. */
void pl_poly_engine_set_formant_mix(PL_PolyEngine* eng, double mix)
{
    if (eng == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0;
    if (mix < 0.0) mix = 0.0;
    if (mix > 1.0) mix = 1.0;
    eng->formantMix = mix;
    pl_voice_pool_set_formant_mix(eng->pool, eng->formantMix);
}

/* WP-62-Rest: LPC-Ordnung (4..64). Kein Umbau, nur Schleifengrenzen. */
void pl_poly_engine_set_lpc_order(PL_PolyEngine* eng, int order)
{
    if (eng == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    eng->lpcOrder = order;
    pl_voice_pool_set_lpc_order(eng->pool, eng->lpcOrder);
}

void pl_poly_engine_set_pitch_offset_semitones(PL_PolyEngine* eng, float semitones)
{
    if (eng == NULL)
        return;
    if (!isfinite(semitones))
        semitones = 0.0f;
    /* Der Parameter pitchSemitones reicht bis +/-24. FREE (WP-46 Schritt 3)
     * addiert hier zusaetzlich den A4-Ausgleich 12*log2(a4/440) (max. rund
     * +/-1,5 Halbtoene), damit die Poly-Notenmathematik den A4-Faktor
     * neutralisiert. Deshalb +/-36 als innere Grenze; der Faktor selbst wird
     * weiterhin auf 0.25..4.0 begrenzt. Fuer die uebrigen Modi aendert sich
     * damit nichts (deren Werte liegen ohnehin in +/-24). */
    if (semitones < -36.0f) semitones = -36.0f;
    if (semitones >  36.0f) semitones =  36.0f;
    PL_ATOMIC_STORE_RLX(&eng->pitchOffsetSemis, semitones);
}

void pl_poly_engine_set_velocity_depth(PL_PolyEngine* eng, float depth01)
{
    if (eng == NULL)
        return;
    if (!isfinite(depth01) || depth01 < 0.0f) depth01 = 0.0f;
    if (depth01 > 1.0f) depth01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&eng->velocityDepth, depth01);
    if (eng->pool != NULL)
        pl_voice_pool_set_velocity_depth(eng->pool, depth01);
}

void pl_poly_engine_set_mod_depth_cents(PL_PolyEngine* eng, float cents)
{
    if (eng == NULL)
        return;
    if (!isfinite(cents) || cents < 0.0f) cents = 0.0f;
    if (cents > 200.0f) cents = 200.0f;
    PL_ATOMIC_STORE_RLX(&eng->modDepthCents, cents);
}

void pl_poly_engine_set_aftertouch_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < PL_AFTERTOUCH_OFF || mode > PL_AFTERTOUCH_VIBRATO)
        mode = PL_AFTERTOUCH_OFF;
    PL_ATOMIC_STORE_RLX(&eng->aftertouchMode, mode);
    if (eng->pool != NULL)
        pl_voice_pool_set_aftertouch_mode(eng->pool, mode);
}

void pl_poly_engine_set_mod_wheel(PL_PolyEngine* eng, float val01)
{
    if (eng == NULL)
        return;
    if (!isfinite(val01) || val01 < 0.0f) val01 = 0.0f;
    if (val01 > 1.0f) val01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&eng->modWheelTarget, val01);
}

void pl_poly_engine_set_channel_pressure(PL_PolyEngine* eng, float val01)
{
    if (eng != NULL && eng->pool != NULL)
        pl_voice_pool_set_channel_pressure(eng->pool, val01);
}

void pl_poly_engine_set_poly_aftertouch(PL_PolyEngine* eng, int note, float val01)
{
    if (eng != NULL && eng->pool != NULL)
        pl_voice_pool_set_poly_aftertouch(eng->pool, note, val01);
}

void pl_poly_engine_set_env_adsr(PL_PolyEngine* eng, float attackMs,
                                 float decayMs, float sustainPct,
                                 float releaseMs)
{
    if (eng == NULL)
        return;
    if (!isfinite(attackMs) || attackMs < 0.0f) attackMs = 0.0f;
    if (attackMs > 2000.0f) attackMs = 2000.0f;
    if (!isfinite(decayMs) || decayMs < 0.0f) decayMs = 0.0f;
    if (decayMs > 2000.0f) decayMs = 2000.0f;
    if (!isfinite(sustainPct) || sustainPct < 0.0f) sustainPct = 0.0f;
    if (sustainPct > 100.0f) sustainPct = 100.0f;
    if (!isfinite(releaseMs) || releaseMs < 20.0f) releaseMs = 20.0f;
    if (releaseMs > 4000.0f) releaseMs = 4000.0f;
    PL_ATOMIC_STORE_RLX(&eng->envAttackMs, attackMs);
    PL_ATOMIC_STORE_RLX(&eng->envDecayMs, decayMs);
    PL_ATOMIC_STORE_RLX(&eng->envSustainPct, sustainPct);
    PL_ATOMIC_STORE_RLX(&eng->envReleaseMs, releaseMs);
    if (eng->pool != NULL)
        pl_voice_pool_set_env_adsr(eng->pool, attackMs, decayMs,
                                   sustainPct, releaseMs);
}

void pl_poly_engine_set_harmony_env_enabled(PL_PolyEngine* eng, int enabled)
{
    if (eng == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&eng->harmonyEnvEnabled, enabled ? 1 : 0);
    if (eng->pool != NULL)
        pl_voice_pool_set_harmony_env_enabled(eng->pool, enabled ? 1 : 0);
}

void pl_poly_engine_retrigger_harmony_slots(PL_PolyEngine* eng,
                                            uint16_t slotMask)
{
    if (eng == NULL || eng->pool == NULL)
        return;
    pl_voice_pool_retrigger_harmony_slots(eng->pool, slotMask);
}

void pl_poly_engine_set_dry_override(PL_PolyEngine* eng,
                                      const float* dryMono, int nSamples)
{
    if (eng == NULL)
        return;
    if (dryMono == NULL || nSamples <= 0) {
        eng->dryOverride = NULL;
        eng->dryOverrideLen = 0;
    } else {
        eng->dryOverride = dryMono;
        eng->dryOverrideLen = nSamples;
    }
}

void pl_poly_engine_set_gate_override(PL_PolyEngine* eng, int wish)
{
    if (eng == NULL)
        return;
    if (wish != PL_POLY_GATE_FORCE_OPEN && wish != PL_POLY_GATE_FORCE_CLOSED
        && wish != PL_POLY_GATE_FROM_VOICED)
        wish = PL_POLY_GATE_NEUTRAL;
    PL_ATOMIC_STORE_RLX(&eng->gateOverride, wish);
}

int pl_poly_engine_get_gate_override(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->gateOverride)
                         : PL_POLY_GATE_NEUTRAL;
}

void pl_poly_engine_set_voice_factor_override(PL_PolyEngine* eng, int voice,
                                              float factor, int valid)
{
    if (eng == NULL || eng->pool == NULL)
        return;
    pl_voice_pool_set_factor_override(eng->pool, voice, factor, valid);
}

/* WP-99e: Trigger in set_harmony_voices koennen VOR dem ersten
 * pl_poly_engine_process() laufen (Fixed-Stack-Slots werden im ersten Block
 * aktiviert). Dann hat der process()-Pfad die Humanize-Einstellungen noch
 * nicht auf die Humanize-Instanz gespiegelt, und der Onset-Zug liefe mit
 * den Defaults (amount = 0). Daher hier vor dem Trigger einmal spiegeln -
 * audio-thread-tauglich (nur Atomik-Lesen + float-Kopien, keine Allokation). */
static void hum_params_sync(PL_PolyEngine* eng)
{
    PL_HumanizeParams hp;

    if (eng == NULL || eng->humanize == NULL)
        return;
    hp.amount      = PL_ATOMIC_LOAD_RLX(&eng->humAmount);
    hp.timingMs    = PL_ATOMIC_LOAD_RLX(&eng->humTimingMs);
    hp.detuneCents = PL_ATOMIC_LOAD_RLX(&eng->humDetuneCents);
    hp.scoop       = PL_ATOMIC_LOAD_RLX(&eng->humScoop);
    hp.dynamics    = PL_ATOMIC_LOAD_RLX(&eng->humDynamics);
    hp.formantSpreadPct = PL_ATOMIC_LOAD_RLX(&eng->humFormantSpreadPct);
    hp.retriggerMs = PL_ATOMIC_LOAD_RLX(&eng->humRetriggerMs);
    hp.voiceCharacterPct = PL_ATOMIC_LOAD_RLX(&eng->humVoiceCharPct);
    pl_humanize_set_params(eng->humanize, &hp);
}

void pl_poly_engine_set_harmony_voices(PL_PolyEngine* eng, int nVoices,
                                       const int* targetNotes,
                                       const float* factors)
{
    int nV, v;

    if (eng == NULL || eng->pool == NULL)
        return;
    hum_params_sync(eng);
    nV = pl_voice_pool_get_effective_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES)
        nV = PL_MAX_VOICES;
    if (targetNotes == NULL || factors == NULL)
        nVoices = 0;
    if (nVoices < 0)
        nVoices = 0;
    if (nVoices > nV)
        nVoices = nV;

    for (v = 0; v < nV; ++v) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        if (vo == NULL)
            continue;
        if (v < nVoices) {
            const float f = factors[v];
            /* WP-82: neuer Onset ODER neuer Ziel-Ton -> Humanize neu ziehen. */
            if (!eng->humPrevHarmonyActive[v]
                || eng->humPrevHarmonyNote[v] != targetNotes[v])
                pl_humanize_trigger_voice(eng->humanize, v);
            pl_voice_pool_activate_slot(eng->pool, v, targetNotes[v], 127, f);
            pl_voice_pool_set_factor_override(eng->pool, v, f, 1);
            eng->humPrevHarmonyActive[v] = 1;
            eng->humPrevHarmonyNote[v] = targetNotes[v];
        } else {
            pl_voice_pool_release_slot(eng->pool, v);
            if (vo->state == PL_VOICE_IDLE)
                pl_voice_pool_set_factor_override(eng->pool, v, 1.0f, 0);
            eng->humPrevHarmonyActive[v] = 0;
            eng->humPrevHarmonyNote[v] = -1;
        }
    }
}

void pl_poly_engine_clear_harmony_voices(PL_PolyEngine* eng)
{
    int nV, v;

    if (eng == NULL || eng->pool == NULL)
        return;
    nV = pl_voice_pool_get_effective_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES)
        nV = PL_MAX_VOICES;
    for (v = 0; v < nV; ++v) {
        pl_voice_pool_release_slot(eng->pool, v);
        pl_voice_pool_set_factor_override(eng->pool, v, 1.0f, 0);
        eng->humPrevHarmonyActive[v] = 0;
        eng->humPrevHarmonyNote[v] = -1;
    }
}

/* --- WP-82/WP-99c: Voice-Humanizing --------------------------------------- */

void pl_poly_engine_set_humanize(PL_PolyEngine* eng,
                                 const PL_HumanizeParams* p)
{
    if (eng == NULL)
        return;
    if (p == NULL) {
        PL_ATOMIC_STORE_RLX(&eng->humAmount, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humTimingMs, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humDetuneCents, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humScoop, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humDynamics, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humFormantSpreadPct, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humRetriggerMs, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humVoiceCharPct, 0.0f);
        return;
    }
    PL_ATOMIC_STORE_RLX(&eng->humAmount, p->amount);
    PL_ATOMIC_STORE_RLX(&eng->humTimingMs, p->timingMs);
    PL_ATOMIC_STORE_RLX(&eng->humDetuneCents, p->detuneCents);
    PL_ATOMIC_STORE_RLX(&eng->humScoop, p->scoop);
    PL_ATOMIC_STORE_RLX(&eng->humDynamics, p->dynamics);
    PL_ATOMIC_STORE_RLX(&eng->humFormantSpreadPct, p->formantSpreadPct);
    PL_ATOMIC_STORE_RLX(&eng->humRetriggerMs, p->retriggerMs);
    {
        float vc = isfinite(p->voiceCharacterPct) ? p->voiceCharacterPct
                                                  : 0.0f;
        if (vc < 0.0f) vc = 0.0f;
        if (vc > 100.0f) vc = 100.0f;
        PL_ATOMIC_STORE_RLX(&eng->humVoiceCharPct, vc);
    }
}

void pl_poly_engine_get_humanize_telemetry(const PL_PolyEngine* eng,
                                           float* outCents8,
                                           float* outDelayMs8,
                                           float* outFormantPct,
                                           float* outGain)
{
    if (eng == NULL || eng->humanize == NULL) {
        int v;
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            if (outCents8 != NULL)
                outCents8[v] = 0.0f;
            if (outDelayMs8 != NULL)
                outDelayMs8[v] = 0.0f;
            if (outFormantPct != NULL)
                outFormantPct[v] = 0.0f;
            if (outGain != NULL)
                outGain[v] = 1.0f;
        }
        return;
    }
    pl_humanize_get_telemetry(eng->humanize, outCents8, outDelayMs8,
                              outFormantPct, outGain);
}

void pl_poly_engine_set_harmony_pans(PL_PolyEngine* eng, int nVoices,
                                     const float* pans)
{
    int v;

    if (eng == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        eng->harmonyPan[v] = 0.0f;
    if (pans != NULL && nVoices > 0) {
        if (nVoices > PL_MAX_VOICES)
            nVoices = PL_MAX_VOICES;
        for (v = 0; v < nVoices; ++v) {
            float p = pans[v];
            if (!isfinite(p)) p = 0.0f;
            if (p < -1.0f) p = -1.0f;
            if (p >  1.0f) p =  1.0f;
            eng->harmonyPan[v] = p;
        }
        eng->harmonyPanActive = 1;
    } else {
        eng->harmonyPanActive = 0;
    }
}

void pl_poly_engine_clear_harmony_pans(PL_PolyEngine* eng)
{
    int v;

    if (eng == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        eng->harmonyPan[v] = 0.0f;
    eng->harmonyPanActive = 0;
}

void pl_poly_engine_set_voice_ceiling(PL_PolyEngine* eng, int ceiling)
{
    if (eng != NULL)
        pl_voice_pool_set_voice_ceiling(eng->pool, ceiling);
}

int pl_poly_engine_get_max_voices(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? pl_voice_pool_get_max_voices(eng->pool) : 0;
}

int pl_poly_engine_get_effective_max_voices(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? pl_voice_pool_get_effective_max_voices(eng->pool) : 0;
}

int pl_poly_engine_get_latency(const PL_PolyEngine* eng)
{
    return poly_latency(eng);
}

int pl_poly_engine_nominal_latency_for_config(
    int motor, int fftSize, int psyncWindowMs, double sampleRate,
    int beatboxEnabled, int formantLookahead, int formantMode,
    int pitchSource, int detectorSyncMode, float detectorSyncMs)
{
    const double sr = (sampleRate > 0.0) ? sampleRate : 48000.0;
    const int fft = (fftSize > 0) ? fftSize : PL_POLY_FFT_SIZE;
    const int look = (formantLookahead != 0
                      && motor != PL_VOICE_MOTOR_VOCODER)
        ? pl_lpc_lookahead_samples(sr) : 0;
    const int base = poly_nominal_base_latency(
        motor, fft, psyncWindowMs, sr, (beatboxEnabled != 0) ? 1 : 0, look);
    int syncActive = 1;
    int ringLen;
    float effMs;

    (void)formantMode;
    if (pitchSource == 0 /* PL_SRC_FREE */
        || pitchSource == 6 /* PL_SRC_FIXED_STACK */)
        syncActive = 0;
    if (detectorSyncMode < PL_POLY_SYNC_OFF
        || detectorSyncMode > PL_POLY_SYNC_MANUAL)
        detectorSyncMode = PL_POLY_SYNC_OFF;
    if (detectorSyncMode == PL_POLY_SYNC_AUTO)
        effMs = 0.0f;   /* Auto-Ziel ist Konfigurationszeit (Detektor) */
    else
        effMs = detectorSyncMs;
    ringLen = poly_next_pow2(
        (int)ceil((double)PL_POLY_SYNC_MAX_MS * 0.001 * sr) + 16);
    return base + poly_nominal_sync_delay(base, sr, detectorSyncMode,
                                          syncActive, effMs, ringLen);
}

void pl_poly_engine_get_wsola_resync(const PL_PolyEngine* eng,
                                     int* samplesOut, int* matchFramesOut)
{
    if (samplesOut != NULL)
        *samplesOut = (eng != NULL) ? eng->wsolaResyncSamples : 0;
    if (matchFramesOut != NULL)
        *matchFramesOut = (eng != NULL) ? eng->wsolaResyncMatchFrames : 0;
}

void pl_poly_engine_set_motor(PL_PolyEngine* eng, int motor)
{
    if (eng == NULL)
        return;
    if (motor < PL_VOICE_MOTOR_VOCODER || motor > PL_VOICE_MOTOR_MULTIRES)
        motor = PL_VOICE_MOTOR_VOCODER;
    eng->motor = motor;
}

int pl_poly_engine_get_motor(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->motor : PL_VOICE_MOTOR_VOCODER;
}

void pl_poly_engine_set_transient_bypass(PL_PolyEngine* eng, int enabled)
{
    int on;
    if (eng == NULL)
        return;
    on = enabled ? 1 : 0;
    PL_ATOMIC_STORE_RLX(&eng->tbEnabled, on);
}

int pl_poly_engine_get_transient_bypass(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->tbEnabled) : 0;
}

void pl_poly_engine_set_psync_window_ms(PL_PolyEngine* eng, int windowMs)
{
    if (eng == NULL)
        return;
    if (windowMs < 1) windowMs = 1;
    if (windowMs > 1000) windowMs = 1000;
    eng->psyncWindowMs = windowMs;
}

int pl_poly_engine_get_psync_window_ms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->psyncWindowMs : 40;
}

/* WP-96 Teil A: Detector Sync. Vor prepare() setzen; prepare() cacht die
 * wirksame Zusatzverzoegerung und legt die gemeldete Latenz (poly_latency)
 * inklusive Lookahead fest. */
void pl_poly_engine_set_detector_sync_ms(PL_PolyEngine* eng, float syncMs)
{
    if (eng == NULL)
        return;
    if (!isfinite(syncMs) || syncMs < 0.0f)
        syncMs = 0.0f;
    if (syncMs > PL_POLY_SYNC_MAX_MS)
        syncMs = PL_POLY_SYNC_MAX_MS;
    if (syncMs <= 0.5f)
        syncMs = 0.0f;
    eng->detectorSyncMs = syncMs;
}

float pl_poly_engine_get_detector_sync_ms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->detectorSyncMs : 0.0f;
}

/* WP-96b: Betriebsart, automatisches Ziel und Freigabe fuer den Modus. */
void pl_poly_engine_set_detector_sync_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < PL_POLY_SYNC_OFF)
        mode = PL_POLY_SYNC_OFF;
    if (mode > PL_POLY_SYNC_MANUAL)
        mode = PL_POLY_SYNC_MANUAL;
    eng->detectorSyncMode = mode;
}

int pl_poly_engine_get_detector_sync_mode(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->detectorSyncMode : PL_POLY_SYNC_OFF;
}

void pl_poly_engine_set_detector_sync_auto_ms(PL_PolyEngine* eng, float autoMs)
{
    if (eng == NULL)
        return;
    if (!isfinite(autoMs) || autoMs < 0.0f)
        autoMs = 0.0f;
    if (autoMs > PL_POLY_SYNC_MAX_MS)
        autoMs = PL_POLY_SYNC_MAX_MS;
    if (autoMs <= 0.5f)
        autoMs = 0.0f;
    eng->detectorSyncAutoMs = autoMs;
}

float pl_poly_engine_get_detector_sync_auto_ms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->detectorSyncAutoMs : 0.0f;
}

void pl_poly_engine_set_sync_active_for_mode(PL_PolyEngine* eng, int active)
{
    if (eng == NULL)
        return;
    eng->syncActiveForMode = active ? 1 : 0;
}

int pl_poly_engine_get_sync_active_for_mode(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->syncActiveForMode : 1;
}

int pl_poly_engine_get_sync_delay_samples(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->syncDelaySamples : 0;
}

/* WP-96 Teil B: Wet Attack Swell (live atomar) und Detektor-Modus. */
void pl_poly_engine_set_wet_attack_swell_ms(PL_PolyEngine* eng, float swellMs)
{
    if (eng == NULL)
        return;
    if (!isfinite(swellMs) || swellMs < 0.0f)
        swellMs = 0.0f;
    if (swellMs > PL_POLY_SWELL_MAX_MS)
        swellMs = PL_POLY_SWELL_MAX_MS;
    if (swellMs <= 0.5f)
        swellMs = 0.0f;
    PL_ATOMIC_STORE_RLX(&eng->wetAttackSwellMs, swellMs);
}

float pl_poly_engine_get_wet_attack_swell_ms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->wetAttackSwellMs) : 0.0f;
}

void pl_poly_engine_set_detector_driven(PL_PolyEngine* eng, int driven)
{
    if (eng == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&eng->detectorDriven, driven ? 1 : 0);
}

void pl_poly_engine_set_multires_short_fft(PL_PolyEngine* eng, int shortChoice)
{
    if (eng == NULL)
        return;
    if (shortChoice < PL_MULTIRES_SHORT_AUTO) shortChoice = PL_MULTIRES_SHORT_AUTO;
    if (shortChoice > PL_MULTIRES_SHORT_MAX)  shortChoice = PL_MULTIRES_SHORT_MAX;
    eng->multiResShortFft = shortChoice;
}

int pl_poly_engine_get_multires_short_fft(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->multiResShortFft : PL_MULTIRES_SHORT_AUTO;
}

void pl_poly_engine_set_multires_split_hz(PL_PolyEngine* eng, float splitHz)
{
    float clamped;
    if (eng == NULL)
        return;
    if (!isfinite(splitHz) || splitHz <= 0.0f)
        clamped = PL_MULTIRES_DEFAULT_SPLIT_HZ;
    else if (splitHz < PL_MULTIRES_MIN_SPLIT_HZ)
        clamped = PL_MULTIRES_MIN_SPLIT_HZ;
    else if (splitHz > PL_MULTIRES_MAX_SPLIT_HZ)
        clamped = PL_MULTIRES_MAX_SPLIT_HZ;
    else
        clamped = splitHz;
    PL_ATOMIC_STORE_RLX(&eng->multiResSplitHz, clamped);
}

void pl_poly_engine_set_beatbox_bypass(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < 0)
        mode = 0;
    if (mode > 1 + pl_beatbox_sep_model_count())
        mode = 1 + pl_beatbox_sep_model_count();
    eng->beatboxBypass = mode;
    /* Live-Wechsel Nativ <-> NN-Modelle: nur Index/Zeiger, kein Rebuild und
     * keine Latenzaenderung. Bei bereits vorhandenem Separator direkt setzen. */
    if (eng->bbSep != NULL)
        pl_beatbox_sep_set_mode(eng->bbSep, mode);
}

int pl_poly_engine_get_beatbox_bypass(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->beatboxBypass : 0;
}

float pl_poly_engine_get_multires_split_hz(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->multiResSplitHz)
                         : PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

void pl_poly_engine_set_fft_size(PL_PolyEngine* eng, int fftSize, int osamp)
{
    if (eng == NULL)
        return;
    if (fftSize < 512)   fftSize = 512;
    if (fftSize > 16384) fftSize = 16384;
    if (osamp < 2)       osamp = 2;
    if (osamp > 32)      osamp = 32;
    eng->fftSize = fftSize;
    eng->osamp = osamp;
    /* Dry-Tap an die neue (gemeldete) Latenz nachziehen; wirksam beim
     * naechsten prepare bzw. per pl_mix_set_latency-Request. */
    if (eng->mix != NULL)
        pl_mix_set_latency(eng->mix, poly_latency(eng));
}

/* ------------------------------------------------------------------------- */
/*                              Note-Events                                  */
/* ------------------------------------------------------------------------- */

int pl_poly_engine_note_on(PL_PolyEngine* eng, int note, int velocity)
{
    int v, hv;
    uint16_t trigMask = 0u;
    if (eng == NULL || eng->pool == NULL)
        return -1;
    /* Stimmen-Index zurueckgeben (fuer den Noten-Spiegel im Swap-Layer). */
    v = pl_voice_pool_note_on_unison(eng->pool, note, velocity,
                                     note_factor(eng, note),
                                     PL_ATOMIC_LOAD_RLX(&eng->unisonMonoMode),
                                     &trigMask);
    /* WP-82: jeder neue Noten-Onset zieht Detune/Scoop/Delay/Mikro-Pegel neu.
     * WP-100: auch jede neu gestartete Unison-Kopie; in Off (1x) ist die Maske
     * exakt (1u << v), also bit-identisch zum Bestand. */
    for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES && hv < PL_MAX_VOICES; ++hv)
        if (trigMask & (uint16_t)(1u << hv))
            pl_humanize_trigger_voice(eng->humanize, hv);
    return v;
}

void pl_poly_engine_note_off(PL_PolyEngine* eng, int note)
{
    if (eng != NULL)
        pl_voice_pool_note_off(eng->pool, note);
}

void pl_poly_engine_all_notes_off(PL_PolyEngine* eng)
{
    if (eng != NULL)
        pl_voice_pool_all_off(eng->pool);
}

int pl_poly_engine_hold_note(PL_PolyEngine* eng, int note)
{
    if (eng == NULL || eng->pool == NULL || note < 0 || note > 127)
        return -1;
    return pl_voice_pool_hold_note(eng->pool, note, note_factor(eng, note));
}

void pl_poly_engine_release_hold(PL_PolyEngine* eng, int note)
{
    if (eng != NULL)
        pl_voice_pool_note_off(eng->pool, note);
}

int pl_poly_engine_note_takeover(PL_PolyEngine* eng, int note)
{
    if (eng == NULL || eng->pool == NULL)
        return -1;
    return pl_voice_pool_takeover_note(eng->pool, note, note_factor(eng, note));
}

int pl_poly_engine_note_takeover_vel(PL_PolyEngine* eng, int note, int velocity)
{
    int hv;
    uint16_t trigMask = 0u;
    if (eng == NULL || eng->pool == NULL)
        return -1;
    {
        const int v = pl_voice_pool_takeover_unison_vel(
            eng->pool, note, velocity, note_factor(eng, note), &trigMask);
        for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES && hv < PL_MAX_VOICES; ++hv)
            if (trigMask & (uint16_t)(1u << hv))
                pl_humanize_trigger_voice(eng->humanize, hv);
        return v;
    }
}

void pl_poly_engine_snap_factors(PL_PolyEngine* eng)
{
    int nV, v;

    if (eng == NULL || eng->pool == NULL)
        return;

    /* Wirksame Stimmenzahl (WP-46): min(maxVoices, Obergrenze). Im neutralen
     * Default identisch zu maxVoices. */
    nV = pl_voice_pool_get_effective_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES) nV = PL_MAX_VOICES;

    /* Alle klingenden Noten folgen sofort dem aktuellen Ziel (inkl.
     * pitchSemitones/Bend/Vibrato-Offset). */
    for (v = 0; v < nV; v++) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        if (vo == NULL)
            continue;
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING)
            pl_voice_pool_snap_voice_factor(eng->pool, v,
                                            voice_target_factor_v(eng, v, vo, NULL));
        else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0)
            vo->pendingFactor = voice_target_factor_note_v(eng, v, vo,
                                                           vo->pendingNote, NULL);
    }
}

/* ------------------------------------------------------------------------- */
/*                    Gemeinsamer LPC-Motor-Zustandsautomat                  */
/* ------------------------------------------------------------------------- */

/* Die vier LPC-Motoren (PSOLA, PSYNC, WSOLA, MULTIRES) teilen sich denselben
 * Vorlauf-/Blend-/Remove-Gain-Zustandsautomaten. Nur die konkreten Motor-
 * Aufrufe unterscheiden sich; sie liegen in dieser kleinen Operations-Tabelle.
 * Ausfuehrungsreihenfolge und Arithmetik sind identisch zu den frueheren vier
 * Kopien (bit-identisch). */
typedef struct {
    void* directHandle;
    void* lpcHandle;
    void (*reset)(void* h, float frameF);
    void (*processDirect)(void* h, float period, float frameF,
                          const float* in, float* out);
    void (*processLpc)(void* h, float period, float frameF,
                       const float* resid, const float* refIn, float* out);
} PL_PolyMotorOps;

static void motor_reset_psola(void* h, float frameF)
{
    pl_psola_voice_reset((PL_PsolaVoice*)h);
    pl_psola_voice_reset_factor((PL_PsolaVoice*)h, frameF);
}

static void motor_direct_psola(void* h, float period, float frameF,
                               const float* in, float* out)
{
    const float* pin[1];
    float* pout[1];
    pin[0]  = in;
    pout[0] = out;
    pl_psola_voice_set_period((PL_PsolaVoice*)h, period);
    pl_psola_voice_set_factor((PL_PsolaVoice*)h, frameF);
    pl_psola_voice_process((PL_PsolaVoice*)h, pin, pout, 1,
                           PL_POLY_FRAME_SIZE);
}

static void motor_lpc_psola(void* h, float period, float frameF,
                            const float* resid, const float* refIn, float* out)
{
    const float* resPin[1];
    float* resPout[1];
    (void)refIn;
    resPin[0]  = resid;
    resPout[0] = out;
    pl_psola_voice_set_period((PL_PsolaVoice*)h, period);
    pl_psola_voice_set_factor((PL_PsolaVoice*)h, frameF);
    pl_psola_voice_process((PL_PsolaVoice*)h, resPin, resPout, 1,
                           PL_POLY_FRAME_SIZE);
}

static void motor_reset_psync(void* h, float frameF)
{
    pl_psync_reset((PL_Psync*)h);
    pl_psync_reset_factor((PL_Psync*)h, frameF);
}

static void motor_direct_psync(void* h, float period, float frameF,
                               const float* in, float* out)
{
    const float* pin[1];
    float* pout[1];
    pin[0]  = in;
    pout[0] = out;
    pl_psync_set_period((PL_Psync*)h, period);
    pl_psync_set_factor((PL_Psync*)h, frameF);
    pl_psync_process((PL_Psync*)h, pin, pout, 1, PL_POLY_FRAME_SIZE);
}

static void motor_lpc_psync(void* h, float period, float frameF,
                            const float* resid, const float* refIn, float* out)
{
    const float* resPin[1];
    float* resPout[1];
    (void)refIn;
    resPin[0]  = resid;
    resPout[0] = out;
    pl_psync_set_period((PL_Psync*)h, period);
    pl_psync_set_factor((PL_Psync*)h, frameF);
    pl_psync_process((PL_Psync*)h, resPin, resPout, 1, PL_POLY_FRAME_SIZE);
}

static void motor_reset_wsola(void* h, float frameF)
{
    pl_wsola_voice_reset((PL_WsolaVoice*)h);
    pl_wsola_voice_reset_factor((PL_WsolaVoice*)h, frameF);
}

static void motor_direct_wsola(void* h, float period, float frameF,
                               const float* in, float* out)
{
    const float* pin[1];
    float* pout[1];
    (void)period;
    pin[0]  = in;
    pout[0] = out;
    pl_wsola_voice_set_factor((PL_WsolaVoice*)h, frameF);
    pl_wsola_voice_process((PL_WsolaVoice*)h, pin, pout, 1,
                           PL_POLY_FRAME_SIZE);
}

static void motor_lpc_wsola(void* h, float period, float frameF,
                            const float* resid, const float* refIn, float* out)
{
    const float* resPin[1];
    float* resPout[1];
    (void)period;
    resPin[0]  = resid;
    resPout[0] = out;
    pl_wsola_voice_set_factor((PL_WsolaVoice*)h, frameF);
    pl_wsola_voice_process_with_ref((PL_WsolaVoice*)h, resPin, refIn,
                                    resPout, 1, PL_POLY_FRAME_SIZE);
}

static void motor_reset_multires(void* h, float frameF)
{
    pl_multires_voice_reset((PL_MultiresVoice*)h);
    pl_multires_voice_reset_factor((PL_MultiresVoice*)h, frameF);
}

static void motor_direct_multires(void* h, float period, float frameF,
                                  const float* in, float* out)
{
    const float* pin[1];
    float* pout[1];
    (void)period;
    pin[0]  = in;
    pout[0] = out;
    pl_multires_voice_set_factor((PL_MultiresVoice*)h, frameF);
    pl_multires_voice_process((PL_MultiresVoice*)h, pin, pout, 1,
                              PL_POLY_FRAME_SIZE);
}

static void motor_lpc_multires(void* h, float period, float frameF,
                               const float* resid, const float* refIn,
                               float* out)
{
    const float* resPin[1];
    float* resPout[1];
    (void)period;
    (void)refIn;
    resPin[0]  = resid;
    resPout[0] = out;
    pl_multires_voice_set_factor((PL_MultiresVoice*)h, frameF);
    pl_multires_voice_process((PL_MultiresVoice*)h, resPin, resPout, 1,
                              PL_POLY_FRAME_SIZE);
}

/* WP-112: WSOLA-Unison-Phasen-Resync. Helfer sind reichweiten-/allokationsfrei
 * und laufen nur beim WSOLA-Motor mit >= 2 Stimmen auf demselben Faktor. */
static int poly_wsola_resync_path_tag(const PL_PolyEngine* eng,
                                      const PL_Voice* vo)
{
    const int preserve = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(eng->formantMode);
    const int remove = (eng->formantMode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
    if ((preserve || remove) && vo->lpc != NULL && vo->wsolaLpc != NULL)
        return 1;
    if (vo->wsola != NULL)
        return 2;
    return 0;
}

static void poly_wsola_resync_reset_voice(PL_PolyEngine* eng, int v)
{
    eng->wsolaMatchFrames[v] = 0;
    eng->wsolaResyncLeader[v] = -1;
    eng->wsolaResyncPos[v] = 0;
}

static void poly_wsola_resync_prepare(PL_PolyEngine* eng, int v,
                                      int pathTag, PL_WsolaVoice* wv)
{
    const float fv = eng->frameFactor[v];
    int u = -1;
    int i;
    PL_Voice* voU;
    PL_WsolaVoice* wr;
    if (wv == NULL)
        return;
    for (i = 0; i < v; ++i) {
        if (!pl_voice_pool_voice_needs_process(eng->pool, i))
            continue;
        if (eng->wsolaLeaderValid[i] != pathTag)
            continue;
        if (fabsf(fv - eng->frameFactor[i]) < 1.0e-5f) {
            u = i;
            break;
        }
    }
    if (u < 0) {
        poly_wsola_resync_reset_voice(eng, v);
        return;
    }
    if (eng->wsolaResyncLeader[v] != u) {
        voU = pl_voice_pool_get_voice(eng->pool, u);
        if (voU == NULL)
            return;
        wr = (pathTag == 1) ? voU->wsolaLpc : voU->wsola;
        if (wr == NULL)
            return;
        /* Cancel any stale crossfade if the leader changed. */
        eng->wsolaResyncPos[v] = 0;
        if (pl_wsola_voice_phase_differs(wv, wr)) {
            eng->wsolaMatchFrames[v]++;
            if (eng->wsolaMatchFrames[v]
                >= eng->wsolaResyncMatchFrames) {
                eng->wsolaResyncLeader[v] = u;
                eng->wsolaResyncPos[v] = 0;
            }
        } else {
            eng->wsolaMatchFrames[v] = 0;
        }
    }
}

static void poly_wsola_resync_save_apply(PL_PolyEngine* eng, int v,
                                         float* buf, int pathTag)
{
    int u, j;
    if (v < 0 || v >= PL_MAX_VOICES || buf == NULL)
        return;
    memcpy(eng->wsolaLeaderBuf[v], buf,
           (size_t)PL_POLY_FRAME_SIZE * sizeof(float));
    eng->wsolaLeaderValid[v] = pathTag;
    u = eng->wsolaResyncLeader[v];
    if (u < 0 || u >= v || u >= PL_MAX_VOICES)
        return;
    for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
        const int rp = eng->wsolaResyncPos[v];
        const float ph = (rp < eng->wsolaResyncSamples)
            ? ((float)rp / (float)eng->wsolaResyncSamples) : 1.0f;
        const float w = 0.5f - 0.5f
            * cosf(3.14159265358979323846f * ph);
        buf[j] = (1.0f - w) * buf[j] + w * eng->wsolaLeaderBuf[u][j];
        if (eng->wsolaResyncPos[v] < eng->wsolaResyncSamples)
            eng->wsolaResyncPos[v]++;
    }
    if (eng->wsolaResyncPos[v] >= eng->wsolaResyncSamples) {
        PL_Voice* voV = pl_voice_pool_get_voice(eng->pool, v);
        PL_Voice* voU = pl_voice_pool_get_voice(eng->pool, u);
        PL_WsolaVoice* wv = NULL;
        PL_WsolaVoice* wr = NULL;
        if (voV != NULL)
            wv = (pathTag == 1) ? voV->wsolaLpc : voV->wsola;
        if (voU != NULL)
            wr = (pathTag == 1) ? voU->wsolaLpc : voU->wsola;
        if (wv != NULL && wr != NULL)
            pl_wsola_voice_copy_phase_from(wv, wr);
        eng->wsolaResyncLeader[v] = -1;
        eng->wsolaResyncPos[v] = 0;
        eng->wsolaMatchFrames[v] = 0;
    }
}

/* Nach dem WSOLA-Frame: erst vergleichen/zaehlen (beide Stimmen haben den
 * aktuellen Frame jetzt verarbeitet), dann Leaderpuffer sichern und ggf.
 * ueberblenden. */
static void poly_wsola_resync_after_output(PL_PolyEngine* eng, int v,
                                           PL_Voice* vo, int pathTag,
                                           float* buf)
{
    PL_WsolaVoice* wv = (pathTag == 1) ? vo->wsolaLpc : vo->wsola;
    poly_wsola_resync_prepare(eng, v, pathTag, wv);
    poly_wsola_resync_save_apply(eng, v, buf, pathTag);
}

static void poly_process_voice_lpc_motor(PL_PolyEngine* eng, PL_Voice* vo,
                                         const PL_PolyMotorOps* ops,
                                         const float* vIn, float frameF,
                                         float period, int voiceIdx,
                                         int nActiveVoices)
{
    int wsolaTag = 0;
    if (eng->motor == PL_VOICE_MOTOR_WSOLA
        && voiceIdx >= 0 && voiceIdx < PL_MAX_VOICES)
        wsolaTag = poly_wsola_resync_path_tag(eng, vo);
    if (vo->lpc != NULL && ops->lpcHandle != NULL) {
        const float* lpcIn[1];
        float* resid[1];
        const float* synIn[1];
        float* synOut[1];
        const float* blendSrc[1];
        int lpcReady, anyLess, wantPreserve, modePreserve, lpcRun, j;
        int warmDone = 0;   /* Vorlauf endet in DIESEM Frame */
        int needLpc, modeRemove, modeActive, directRun;
        float btgt, bstep, b, gain, dirRms;
        float bramp[PL_POLY_FRAME_SIZE];

        /* 1. Modus & LPC-Analyse zuerst, damit klar ist, ob der Direktpfad
         * noch gebraucht wird. */
        modePreserve = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(eng->formantMode);
        modeRemove = (eng->formantMode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
        modeActive = modePreserve || modeRemove;
        if (modeActive)
            vo->lastActiveFormant = eng->formantMode;
        needLpc = modeActive
                  || (vo->formantWarm != 0)
                  || (vo->formantBlend < 1.0f);
        lpcReady = 0;
        if (needLpc) {
            lpcIn[0] = vIn;
            resid[0] = vo->lpcResid[0];
            /* WP-111/H2: WSOLA-Gruppenlaufzeit ist faktorabhaengig; der
             * Koeffizienten-Zeitbezug folgt dem effektiven Delay. Bei
             * frameF <= 1.02 identisch zur Nominal-Latenz. */
            if (eng->motor == PL_VOICE_MOTOR_WSOLA) {
                pl_lpc_set_delay((PL_Lpc*)vo->lpc,
                    pl_wsola_effective_delay(eng->sampleRate,
                                             (double)frameF));
            }
            pl_lpc_set_factor((PL_Lpc*)vo->lpc, (double)frameF);
            pl_lpc_set_nn_voiced(
                (PL_Lpc*)vo->lpc,
                (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0);
            pl_lpc_set_tracking_f0(
                (PL_Lpc*)vo->lpc,
                (eng->detVoiced && eng->detF0 > 0.0f)
                    ? (double)eng->detF0 * (double)frameF
                    : 0.0);
            pl_lpc_analyze((PL_Lpc*)vo->lpc, lpcIn, resid, 1,
                           PL_POLY_FRAME_SIZE);
            lpcReady = pl_lpc_window_full((PL_Lpc*)vo->lpc);
        }
        wantPreserve = modeActive && lpcReady;

        /* 2. Direktpfad nur rechnen, wenn aktiv oder waehrend Vorlauf/Blende
         * (im eingeschwungenen Formant-Modus pausiert er). */
        directRun = (!modeActive) || (!wantPreserve)
                    || (vo->formantBlend > 0.0f)
                    || (vo->formantWarm > 0)
                    || (vo->directWarm > 0);
        if (directRun) {
            if (!vo->directWasRun && vo->directHasRun) {
                ops->reset(ops->directHandle, frameF);
                vo->directWarm = poly_motor_delay(eng);
            }
            vo->directHasRun = 1;
            ops->processDirect(ops->directHandle, period, frameF, vIn,
                               eng->voiceFrame[0]);
            if (wsolaTag == 2)
                poly_wsola_resync_after_output(eng, voiceIdx, vo, 2,
                                               eng->voiceFrame[0]);
        }
        vo->directWasRun = directRun;

        /* 3. Zustandsmaschine LPC-Pfad / Direkt-Vorlauf */
        if (!modeActive) {
            if (vo->formantBlend >= 1.0f)
                vo->formantWarm = 0;
        } else if (vo->formantWarm == 0
                   && vo->formantBlend >= 1.0f) {
            vo->formantWarm = (int)(PL_POLY_FORMANT_WARM_MS
                                    * 0.001 * eng->sampleRate);
            vo->warmInRms = 0.0f;
            vo->warmPathRms = 0.0f;
        }
        if (vo->directWarm > 0) {
            btgt = 0.0f;             /* Direktpfad waermt vor */
            vo->directWarm -= PL_POLY_FRAME_SIZE;
            if (vo->directWarm < 0)
                vo->directWarm = 0;
        } else if (vo->formantWarm > 0) {
            btgt = 1.0f;             /* noch Direktpfad */
            vo->formantWarm -= PL_POLY_FRAME_SIZE;
            if (vo->formantWarm <= 0) {
                vo->formantWarm = -1; /* Vorlauf fertig */
                warmDone = 1;
            }
        } else if (vo->formantWarm < 0) {
            btgt = wantPreserve ? 0.0f : 1.0f; /* einblenden */
        } else {
            btgt = 1.0f;             /* ruht: Direktpfad */
        }

        /* 4. Blende je Sample (0 = LPC, 1 = Direktpfad). */
        bstep = (float)(1.0 / (PL_POLY_FORMANT_BLEND_MS
                               * 0.001 * eng->sampleRate));
        anyLess = 0;
        b = vo->formantBlend;
        for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
            if (b < btgt) {
                b += bstep;
                if (b > btgt) b = btgt;
            } else if (b > btgt) {
                b -= bstep;
                if (b < btgt) b = btgt;
            }
            bramp[j] = b;
            if (b < 1.0f)
                anyLess = 1;
        }
        vo->formantBlend = bramp[PL_POLY_FRAME_SIZE - 1];

        /* 5. LPC-Seite. */
        lpcRun = anyLess || (vo->formantWarm > 0) || modeActive;
        if (lpcRun && !vo->lpcWasRun && vo->lpcHasRun) {
            ops->reset(ops->lpcHandle, frameF);
        }
        vo->lpcWasRun = lpcRun;
        if (lpcRun) {
            vo->lpcHasRun = 1;
            ops->processLpc(ops->lpcHandle, period, frameF,
                            vo->lpcResid[0], vIn, vo->lpcOut[0]);
            if (wsolaTag == 1)
                poly_wsola_resync_after_output(eng, voiceIdx, vo, 1,
                                               vo->lpcOut[0]);
            if (anyLess || vo->formantWarm > 0 || warmDone) {
                /* WP-110: Voice Character wirkt in Formant Preserve und Flat
                 * (Remove) auf dem gepitchten Residuum, VOR der
                 * Vokaltrakt-Filterung. Bei 0 % oder Formant = Off bleibt der
                 * Pfad bit-identisch unberuehrt. */
                {
                    const float humAmt =
                        PL_ATOMIC_LOAD_RLX(&eng->humAmount);
                    const float vcPct =
                        PL_ATOMIC_LOAD_RLX(&eng->humVoiceCharPct);
                    const float effVc = humAmt * (vcPct * 0.01f);
                    const int vcSlotOk =
                        (voiceIdx >= 0 && voiceIdx < PL_MAX_VOICES);
                    const int vcModeActive = modePreserve || modeRemove;
                    const int vcActive =
                        (effVc > 1.0e-5f && vcSlotOk && vcModeActive) ? 1 : 0;
                    if (vcSlotOk) {
                        if (vcActive) {
                            if (!eng->voiceCharWasActive[voiceIdx])
                                pl_voice_char_reset(
                                    &eng->voiceChar[voiceIdx]);
                            float targetF0 = 220.0f * frameF;
                            if (eng->detVoiced && eng->detF0 > 20.0f) {
                                targetF0 = eng->detF0 * frameF;
                            } else if (vo->note >= 0 && vo->note <= 127) {
                                targetF0 = 440.0f * powf(2.0f,
                                    ((float)vo->note - 69.0f) / 12.0f);
                            }
                            const int vcVoiced =
                                (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0;
                            PL_HumanizeChar hc = { 0.0f, 0.0f, 0.0f };
                            if (eng->humanize != NULL) {
                                pl_humanize_voice_char(eng->humanize,
                                                       voiceIdx, &hc);
                            }
                            pl_voice_char_process(
                                &eng->voiceChar[voiceIdx],
                                vo->lpcOut[0], PL_POLY_FRAME_SIZE,
                                effVc, targetF0, vcVoiced,
                                nActiveVoices,
                                hc.tiltNorm, hc.breathAmt, hc.gritAmt);
                            eng->voiceCharWasActive[voiceIdx] = 1;
                        } else if (eng->voiceCharWasActive[voiceIdx]) {
                            pl_voice_char_reset(&eng->voiceChar[voiceIdx]);
                            eng->voiceCharWasActive[voiceIdx] = 0;
                        }
                    }
                }
                const int usePreserve = modePreserve
                    || (!modeActive
                        && SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(
                            vo->lastActiveFormant));
                const int useRemove = modeRemove
                    || (!modeActive
                        && vo->lastActiveFormant
                               == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
                if (usePreserve) {
                    synIn[0]  = vo->lpcOut[0];
                    synOut[0] = vo->lpcResid[0];
                    pl_lpc_synthesize((PL_Lpc*)vo->lpc, synIn, synOut, 1,
                                      PL_POLY_FRAME_SIZE);
                    blendSrc[0] = vo->lpcResid[0];
                } else {
                    /* "entfernen": P(e) ohne Forward-Filter. */
                    blendSrc[0] = vo->lpcOut[0];
                }
                /* Pegel mit dem im Vorlauf gemessenen Verhaeltnis anheben,
                 * damit "entfernen" nicht leise wird. */
                gain = 1.0f;
                dirRms = 0.0f;
                if (useRemove) {
                    if (vo->removeGain <= 0.0f
                        && vo->warmPathRms > 1.0e-9f)
                        vo->removeGain = vo->warmInRms / vo->warmPathRms;
                    dirRms = (float)poly_frame_rms(
                        directRun ? eng->voiceFrame[0] : vIn,
                        PL_POLY_FRAME_SIZE);
                    gain = vo->removeGain;
                    if (gain < 1.0f) gain = 1.0f;
                    if (gain > 1024.0f) gain = 1024.0f;
                }
                if (lpcReady && (vo->formantWarm > 0 || warmDone)) {
                    const float dRms = (float)poly_frame_rms(
                        directRun ? eng->voiceFrame[0] : vIn,
                        PL_POLY_FRAME_SIZE);
                    const float pRms = (float)poly_frame_rms(
                        blendSrc[0], PL_POLY_FRAME_SIZE);
                    if (vo->warmInRms <= 0.0f) {
                        vo->warmInRms = dRms;
                        vo->warmPathRms = pRms;
                    } else {
                        vo->warmInRms += 0.16f * (dRms - vo->warmInRms);
                        vo->warmPathRms += 0.16f * (pRms - vo->warmPathRms);
                    }
                }
                /* Ausgabe ueberblenden: b=1 Direkt, b=0 LPC. */
                if (!directRun) {
                    for (j = 0; j < PL_POLY_FRAME_SIZE; ++j)
                        eng->voiceFrame[0][j] = gain * blendSrc[0][j];
                } else {
                    for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                        const float bj = bramp[j];
                        eng->voiceFrame[0][j] =
                            bj * eng->voiceFrame[0][j]
                            + (1.0f - bj) * gain * blendSrc[0][j];
                    }
                }
                if (useRemove && dirRms > 1.0e-9f) {
                    const float oR = (float)poly_frame_rms(
                        eng->voiceFrame[0], PL_POLY_FRAME_SIZE);
                    if (oR > 1.0e-9f) {
                        float corr = dirRms / oR;
                        if (corr < 0.9f) corr = 0.9f;
                        if (corr > 1.1f) corr = 1.1f;
                        vo->removeGain *= corr;
                        if (vo->removeGain < 1.0f)
                            vo->removeGain = 1.0f;
                        if (vo->removeGain > 1024.0f)
                            vo->removeGain = 1024.0f;
                    }
                }
            }
        }
        return;
    }

    /* Kein LPC-Pfad vorhanden: reiner Direktpfad. */
    vo->directHasRun = 1;
    vo->directWasRun = 1;
    ops->processDirect(ops->directHandle, period, frameF, vIn,
                       eng->voiceFrame[0]);
    if (wsolaTag == 2)
        poly_wsola_resync_after_output(eng, voiceIdx, vo, 2,
                                       eng->voiceFrame[0]);
}

/* --- Stage-1-Helfer: Blockvorbereitung, Zaehler, Humanize, Tracking ----- */

static int poly_prepare_block_swell(PL_PolyEngine* eng, double* duckStep,
                                    double* riseStep, int* pluckHold)
{
    const float swellMs = PL_ATOMIC_LOAD_RLX(&eng->wetAttackSwellMs);
    const int detDriven = PL_ATOMIC_LOAD_RLX(&eng->detectorDriven);
    if (!(swellMs > 0.0f) || !detDriven || !(eng->sampleRate > 0.0)) {
        eng->swellPos = 1.0;
        eng->swellPluckLeft = 0;
        eng->swellFlushLeft = 0;
        eng->swellGotOnset = 0;
        eng->swellInFast = 0.0;
        eng->swellInSlow = 0.0;
        return 0;
    }
    *duckStep = 1.0 / (0.004 * eng->sampleRate);
    *riseStep = 1.0 / ((double)swellMs * 0.001 * eng->sampleRate);
    if (!isfinite(*riseStep) || *riseStep <= 0.0)
        *riseStep = 1.0;
    *pluckHold = (int)(0.030 * eng->sampleRate);
    if (*pluckHold < 1)
        *pluckHold = 1;
    return 1;
}

static void poly_update_block_counters(PL_PolyEngine* eng, int nV)
{
    int v;
    (void)v;
    {
        int primeAny = 0;
        for (v = 0; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            if (pl_voice_pool_voice_needs_process(eng->pool, v)) {
                PL_ATOMIC_ADD_RLX(&eng->ctrProcessed, 1ull);
                if (vo != NULL && vo->state == PL_VOICE_PRIMING)
                    primeAny = 1;
            } else {
                PL_ATOMIC_ADD_RLX(&eng->ctrSkipped, 1ull);
            }
        }
        if (primeAny)
            PL_ATOMIC_ADD_RLX(&eng->ctrPrimeBlocks, 1ull);
    }
}

static int poly_step_block_humanize(PL_PolyEngine* eng, int nV,
                                    int nSamples)
{
    int v;
    int humActive = 0;
    (void)v;
    if (eng->humanize != NULL) {
        PL_HumanizeParams hp;
        hp.amount      = PL_ATOMIC_LOAD_RLX(&eng->humAmount);
        hp.timingMs    = PL_ATOMIC_LOAD_RLX(&eng->humTimingMs);
        hp.detuneCents = PL_ATOMIC_LOAD_RLX(&eng->humDetuneCents);
        hp.scoop       = PL_ATOMIC_LOAD_RLX(&eng->humScoop);
        hp.dynamics    = PL_ATOMIC_LOAD_RLX(&eng->humDynamics);
        hp.formantSpreadPct =
            PL_ATOMIC_LOAD_RLX(&eng->humFormantSpreadPct);
        hp.retriggerMs = PL_ATOMIC_LOAD_RLX(&eng->humRetriggerMs);
        hp.voiceCharacterPct = PL_ATOMIC_LOAD_RLX(&eng->humVoiceCharPct);
        pl_humanize_set_params(eng->humanize, &hp);
        /* C6: auch nach amount -> 0 aktiv bleiben, solange eine Stimme
         * klickfrei ausblendet (25-ms-Rampe). Kalter Bypass bleibt exakt 0. */
        humActive = (hp.amount > 1.0e-6f
                     || pl_humanize_has_active_voice(eng->humanize)) ? 1 : 0;
        /* WP-99c: Universal Attack Retrigger. `eng->detVoiced` laeuft in allen
         * sieben Pitch-Modi bereits mit 0 ms Extra-Latenz. Nach einer
         * stimmlosen Pause >= retriggerMs loest der naechste stimmhafte Block
         * fuer alle aktiven Stimmen einen frischen Onset-Scoop, Drift,
         * Formant-Jitter und Timing-Crossfade aus - VOR dem Tick, damit die
         * Modulation ab Sample 0 des Attacks wirkt. 0 ms = exakter Bypass. */
        {
            const float retrigMs =
                PL_ATOMIC_LOAD_RLX(&eng->humRetriggerMs);
            if (humActive && retrigMs > 0.5f && eng->sampleRate > 0.0
                && nSamples > 0) {
                const float blkMs = (float)((double)nSamples * 1000.0
                                            / eng->sampleRate);
                const int voicedNow = (eng->detVoiced != 0) ? 1 : 0;
                if (!voicedNow) {
                    eng->humUnvoicedMs += blkMs;
                    if (eng->humUnvoicedMs > 1000.0f)
                        eng->humUnvoicedMs = 1000.0f;
                } else {
                    if (!eng->humWasVoiced
                        && eng->humUnvoicedMs >= retrigMs) {
                        int hv;
                        for (hv = 0;
                             hv < nV && hv < PL_HUMANIZE_MAX_VOICES; ++hv) {
                            if (pl_voice_pool_voice_needs_process(eng->pool,
                                                                  hv))
                                pl_humanize_trigger_voice(eng->humanize, hv);
                        }
                    }
                    eng->humUnvoicedMs = 0.0f;
                }
                eng->humWasVoiced = voicedNow;
            } else {
                eng->humUnvoicedMs = 0.0f;
                eng->humWasVoiced = (eng->detVoiced != 0) ? 1 : 0;
            }
        }
        if (humActive) {
            uint16_t mask = 0u;
            for (v = 0; v < nV && v < PL_HUMANIZE_MAX_VOICES; ++v) {
                if (pl_voice_pool_voice_needs_process(eng->pool, v))
                    mask |= (uint16_t)(1u << v);
            }
            pl_humanize_tick_frame(eng->humanize, nSamples, mask);
        }
    }
    return humActive;
}

static void poly_track_voice_factors(PL_PolyEngine* eng, int nV)
{
    int v;
    (void)v;
    {
        const int detOk = eng->detVoiced
            || (PL_ATOMIC_LOAD_RLX(&eng->refMode) == PL_POLY_REF_FIXED_A4);
        /* WP-100b: erst ab dem zweiten stimmhaften Block (prevDetF0 > 0) und
         * nur bei relevanter Aenderung (> 0,5 ct, skaleninvariant: 0.00029
         * relativ). Die 1e-5-Schwelle aus dem Plan feuerte auf Detektor-
         * Rundungsrauschen und erzeugte Motor-Reset-Dips (staccato S2b).
         * Beim ersten Ansatz uebernimmt attackSnap; in offline_render ist
         * detF0 konstant -> detF0Changed bleibt 0, Referenz bit-identisch. */
        const int detF0Changed = (eng->detVoiced && eng->detF0 > 0.0f
            && isfinite(eng->detF0)
            && eng->prevDetF0 > 0.0f
            && fabsf(eng->detF0 - eng->prevDetF0)
                   > 0.00029f * eng->prevDetF0) ? 1 : 0;
        const float snapPeriod = (eng->periodSnap && eng->detVoiced
                                  && eng->detF0 > 0.0f)
            ? (float)(eng->sampleRate / (double)eng->detF0) : 0.0f;
        for (v = 0; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            if (vo == NULL)
                continue;
            if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING
                || vo->state == PL_VOICE_PRIMING) {
                int vibActive = 0;
                const float humSemis =
                    pl_humanize_voice_semis(eng->humanize, v);
                (void)voice_vib_semis(eng, v, vo, &vibActive);
                const int modActive = (vibActive != 0) || (humSemis != 0.0f);
                const int glideActive = (vo->glideCurMidi >= 0.0f);
                const int detMidi = poly_is_det_midi_voice(eng, vo);
                /* WP-99b: Bei aktivem Glide/Modulationspfad ist `tgt` der
                 * STRIKT unmodulierte Basis-Faktor. Vibrato und Humanizer
                 * (Pitch Drift, Onset Scoop) setzt poly_update_frame_factors()
                 * danach exakt einmal auf; Glide daempft sie nie. Ohne
                 * Modulation ist der Wert bit-identisch zum Altpfad. */
                const float tgt = (glideActive || modActive)
                    ? voice_base_target_factor_v(eng, vo)
                    : voice_target_factor_v(eng, v, vo, NULL);

                if (snapPeriod > 0.0f)
                    pl_voice_pool_snap_voice_period(eng->pool, v, snapPeriod);

                if (!vo->factorOverrideValid && !detOk) {
                    /* WP-100b: stimmlose Pause. Faktor, Startfaktor und
                     * Glide-Lage bleiben unangetastet; der letzte gueltige
                     * Stand wird gehalten statt auf 1.0 zu driften. */
                    if (vo->state == PL_VOICE_PRIMING)
                        vo->appliedFactor = 0.0f;
                    else if (glideActive || modActive)
                        vo->appliedFactor =
                            poly_voice_effective_factor_now(eng, v, vo);
                    else
                        vo->appliedFactor =
                            pl_voice_pool_get_smoothed_factor(eng->pool, v);
                    continue;
                }

                if (glideActive) {
                    /* WP-92 (Follow-up): Die eigentliche Portamento-Glaettung
                     * laeuft EINMAL pro Frame in poly_update_frame_factors();
                     * hier wird nur das unmodulierte Noten-Ziel nachgefuehrt.
                     * Kein Snap durch attackSnap/Humanize/Vibrato - das
                     * wuerde den Glide toeten. WP-100b: Beim Ansatz bleibt
                     * die MIDI-Glide-Position erhalten, nur die Basis wird
                     * sofort auf die aktuelle detF0 gezogen. */
                    vo->factor = tgt;
                    if (eng->attackSnap)
                        vo->glideCurFactor = note_factor_float_ex(
                            eng, (double)vo->glideCurMidi, 0.0f);
                } else if (modActive) {
                    /* WP-100b: Live-Kompensation und Ansatz snappen sofort;
                     * das MIDI-Portamento selbst laeuft ueber glideCurMidi. */
                    vo->factor = tgt;
                    if (eng->attackSnap || (detMidi && detF0Changed)) {
                        /* CRITICAL: startFactor mitziehen, sonst snappt das
                         * Priming-Ende im Pool zurueck auf 1.0. */
                        vo->startFactor = tgt;
                        vo->glideCurFactor = tgt;
                        if (vo->state != PL_VOICE_PRIMING)
                            pl_voice_pool_snap_dsp_factor(
                                eng->pool, v,
                                poly_voice_effective_factor_now(eng, v, vo));
                    }
                } else if (eng->attackSnap || (detMidi && detF0Changed)) {
                    /* Attack oder relevante detF0-Aenderung: Faktor SOFORT
                     * setzen (Snap). `Glide` bleibt reines Noten-Portamento. */
                    pl_voice_pool_snap_voice_factor(eng->pool, v, tgt);
                } else if (vo->factorOverrideValid || detOk) {
                    /* Ein gueltiger externer Override wird unabhaengig von der
                     * Detection nachgezogen (REFERENCE haelt selbst den letzten
                     * Wert); ohne Override gilt unveraendert die alte Bedingung
                     * detOk -> bit-identisches Neutralverhalten. */
                    pl_voice_pool_set_voice_factor(eng->pool, v, tgt);
                    vo->glideCurFactor = vo->factor;
                }

                /* Paket I.4: Telemetrie-Spiegel des live an die Engine
                 * gegebenen Faktors. Priming meldet 0; bei Glide/Modulation
                 * liegt der exakte Frame-Wert vor, sonst der Motor-Ist-Wert
                 * (nicht mehr das gesprungene Ziel). */
                if (vo->state == PL_VOICE_PRIMING)
                    vo->appliedFactor = 0.0f;
                else if (glideActive || modActive)
                    vo->appliedFactor =
                        poly_voice_effective_factor_now(eng, v, vo);
                else
                    vo->appliedFactor =
                        pl_voice_pool_get_smoothed_factor(eng->pool, v);
            } else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0) {
                vo->pendingFactor = voice_target_factor_note_v(eng, v, vo,
                                                               vo->pendingNote,
                                                               NULL);
                vo->appliedFactor = 0.0f;
            } else {
                vo->appliedFactor = 0.0f;
            }
        }
        /* WP-100b: Basis fuer den Block-Vergleich merken. Nur gueltige,
         * stimmhafte Werte; in Pausen bleibt der letzte stimmhafte Block
         * stehen (der Ansatz danach uebernimmt attackSnap). Ein bedingtes
         * Nachfuehren erst beim Snap wurde gemessen und verworfen: auf einem
         * steady Ton sammelt sich Detektor-Drift an und periodische
         * Motor-Resets erzeugen Dips (staccato S1/S2b). */
        if (eng->detVoiced && eng->detF0 > 0.0f && isfinite(eng->detF0))
            eng->prevDetF0 = eng->detF0;
        if (eng->attackSnap)
            eng->attackSnap = 0;
        if (eng->periodSnap)
            eng->periodSnap = 0;
    }
}

/* --- Stage-1-Helfer: Sample-AGC/Swell und Frame-Verarbeitung ------------- */

/* WP-112: Prueft, ob alle aktiven Stimmen aktuell denselben Pitch-Faktor
 * teilen (Unison). Fuer den Kaltstart-Zweig der Transienten-Pegelnachfuehrung:
 * nur dort ist die 1/sqrt(N)-Annahme gerechtfertigt; Akkorde mit bewusst
 * verschiedenen Faktoren behalten im Transienten-only-Kaltstart Unity. */
static int poly_active_factors_uniform(const PL_PolyEngine* eng)
{
    float f0 = 0.0f;
    int seen = 0;
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (!pl_voice_pool_voice_needs_process(eng->pool, v))
            continue;
        if (!seen) {
            f0 = eng->frameFactor[v];
            seen = 1;
        } else if (fabsf(eng->frameFactor[v] - f0) >= 1.0e-5f) {
            return 0;
        }
    }
    return 1;
}

static void poly_mix_sample_agc_swell(PL_PolyEngine* eng, int nCh, float* wet,
                                      const float* raw, unsigned inValid,
                                      int gateWish, float* wetSq,
                                      int swellActive, double swellDuckStep,
                                      double swellRiseStep,
                                      int swellPluckHold,
                                      int dryOverrideActive,
                                      float dryOverrideValue)
{
    int ch;
    float wetSqLocal = 0.0f;
    float tbScale = 1.0f;
    (void)ch;
        const float rawDry = (inValid & 1u) ? raw[0] : 0.0f;
        const float dryMono = dryOverrideActive ? dryOverrideValue : rawDry;
        const int activeVoices = pl_voice_pool_active_count(eng->pool);
        const int bbActive = (eng->beatboxBypass != 0 && eng->bbSep != NULL);
        const float bbP = bbActive ? eng->bbPercFrame[eng->fifoIdx] : 0.0f;
        const float tbE = (!bbActive && eng->tbActive)
            ? eng->tbEnv[eng->fifoIdx] : 0.0f;
        const float tbR = (tbE > 0.0f) ? eng->tbRaw[eng->fifoIdx] : 0.0f;
        float gsum = pl_voice_pool_gain_sum(eng->pool);
        float norm;

        pl_mix_push(eng->mix, dryMono);

        for (ch = 0; ch < nCh; ch++)
            wetSqLocal += wet[ch] * wet[ch];
        if (nCh > 0) wetSqLocal /= (float)nCh;

        if (PL_ATOMIC_LOAD_RLX(&eng->mixMode) == PL_MIX_SUM_1_OVER_N) {
            norm = 1.0f / gsum;
        } else if (PL_ATOMIC_LOAD_RLX(&eng->mixMode) == PL_MIX_SUM_1_OVER_SQRT_N) {
            norm = 1.0f / sqrtf(gsum);
        } else {
            /* AUTO_AGC (Paket C.1 + Paket S.3 + Paket G):
             * - Vor-Normierung 1/sqrt(gsum) verhindert Pegelspruenge bei
             *   Akkord-Einsaetzen (1 <-> 4 Stimmen).
             * - Vergleich gegen den latenzausgerichteten Dry-Tap statt
             *   gegen den unverzoegerten Eingang (bei Beatbox-Bypass
             *   abzueglich des perkussiven Anteils = verzoegertes harm).
             * - Freeze in Stille/Pausen (< -50 dBFS), waehrend aktivem
             *   Transienten-Bypass (tbE > 0.05), waehrend perkussiver Bursts
             *   sowie waehrend der ersten 20 ms nach Pausen-Einsatz. */
            /* WP-116 Q1: Bei aktivem Audio-Freeze traegt eng->mix den
             * Live-Dry-Override, waehrend der Motor den eingefrorenen
             * rawDry-Puffer verarbeitet (bereits in Zeile ~4121
             * saeuberlich begrenzt/sanitized). Der AGC-Vergleich muss gegen
             * das tatsaechliche Freeze-Quellsignal laufen, sonst regelt
             * Auto AGC bei fallendem Live-Pegel bis zum Minimum herunter. */
            const float dryD = (!dryOverrideActive && eng->mix != NULL)
                ? pl_mix_last_dry(eng->mix) : rawDry;
            const float dryRef = bbActive ? (dryD - bbP) : dryD;
            const float drySq = dryRef * dryRef;
            const int bbPercBurst = bbActive
                && ((bbP * bbP) > (drySq * 1.5f + 1.0e-5f));
            const float baseNorm = (gsum > 1.0f) ? (1.0f / sqrtf(gsum)) : 1.0f;
            const float wetNormSq = wetSqLocal * baseNorm * baseNorm;
            const float actThrSq = 9.0e-6f; /* ~ -50 dBFS (0.003 RMS) */
            int activeNow;

            eng->inRmsFast  += eng->agcFastCoef * (drySq - eng->inRmsFast);
            eng->wetRmsFast += eng->agcFastCoef * (wetNormSq - eng->wetRmsFast);
            activeNow = (gsum >= 0.5f && eng->inRmsFast > actThrSq) ? 1 : 0;

            if (activeNow && !eng->agcWasActive) {
                eng->agcHoldLeft = (int)(0.020 * eng->sampleRate);
            }
            eng->agcWasActive = activeNow;

            if (tbE <= 0.05f && !bbPercBurst && activeNow
                && eng->wetRmsFast > actThrSq
                && eng->swellPos >= 0.95) {
                if (eng->agcHoldLeft > 0) {
                    eng->agcHoldLeft--;
                } else {
                    float rIn, rWet, tgt;
                    eng->inRmsSlow  += eng->agcRmsCoef * (drySq - eng->inRmsSlow);
                    eng->wetRmsSlow += eng->agcRmsCoef * (wetNormSq - eng->wetRmsSlow);
                    rIn = sqrtf(eng->inRmsSlow + 1e-12f);
                    rWet = sqrtf(eng->wetRmsSlow + 1e-12f);
                    tgt = rIn / rWet;
                    if (!isfinite(tgt)) tgt = 1.0f;
                    if (tgt < 0.35f) tgt = 0.35f;   /* max. ~ -9 dB */
                    if (tgt > 2.0f)  tgt = 2.0f;    /* max. +6 dB */
                    eng->agcGain += eng->agcCoef * (tgt - eng->agcGain);
                    if (!isfinite(eng->agcGain)) eng->agcGain = 1.0f;
                }
            }
            norm = baseNorm * eng->agcGain;
        }

        for (ch = 0; ch < nCh; ch++)
            wet[ch] *= norm;

        /* WP-112: Multi-Voice-Pegelnachfuehrung fuer den Transienten-Bypass.
         * Bei 1 Stimme (gsum <= 1.01) exakt 1.0 und Zustand neutral: der
         * Ausgang bleibt 100 % bit-identisch. Bei mehreren Stimmen folgt der
         * Bypass dem stimmhaften Wet/Dry-RMS-Verhaeltnis nach der
         * Normierung, damit Zischlaute bei dekorrelierten Stimmen nicht um
         * +6..+16 dB herausspringen. */
        if (gsum <= 1.01f) {
            eng->tbGainCur  = 1.0f;
            eng->tbRmsPrimed = 0;
            tbScale = 1.0f;
        } else if (!bbActive) {
            /* WP-116 Q1: Gleiche Freeze-Quellreferenz wie im AUTO_AGC-Zweig
             * oben: bei dryOverrideActive traegt eng->mix den Live-Anteil,
             * der Motor verarbeitet aber rawDry (eingefrorener Loop). */
            const float dryD = (!dryOverrideActive && eng->mix != NULL)
                ? pl_mix_last_dry(eng->mix) : rawDry;
            const float drySq = dryD * dryD;
            const float postWetSq = wetSqLocal * norm * norm;

            if (tbE <= 0.05f && drySq > 9.0e-6f && postWetSq > 1.0e-8f
                && eng->swellPos >= 0.95) {
                if (!eng->tbRmsPrimed) {
                    eng->tbDryRmsSq  = drySq;
                    eng->tbWetRmsSq  = postWetSq;
                    eng->tbRmsPrimed = 1;
                } else {
                    eng->tbDryRmsSq += eng->tbRmsCoef
                                     * (drySq - eng->tbDryRmsSq);
                    eng->tbWetRmsSq += eng->tbRmsCoef
                                     * (postWetSq - eng->tbWetRmsSq);
                }
            }
            if (eng->tbRmsPrimed) {
                float tgt = sqrtf(eng->tbWetRmsSq
                                  / (eng->tbDryRmsSq + 1.0e-12f));
                if (!isfinite(tgt)) tgt = 1.0f;
                if (tgt < 0.125f) tgt = 0.125f; /* -18 dB floor */
                if (tgt > 1.25f)  tgt = 1.25f;  /* +2 dB cap */
                eng->tbGainCur += eng->tbGainCoef * (tgt - eng->tbGainCur);
                if (!isfinite(eng->tbGainCur)) eng->tbGainCur = 1.0f;
                tbScale = eng->tbGainCur;
            } else {
                const int mm = PL_ATOMIC_LOAD_RLX(&eng->mixMode);
                tbScale = (mm == PL_MIX_SUM_1_OVER_N)
                    ? (1.0f / sqrtf(gsum)) : 1.0f;
                if (tbE > 0.0f && mm == PL_MIX_SUM_1_OVER_N
                    && !poly_active_factors_uniform(eng))
                    tbScale = 1.0f;
                if (tbScale < 0.125f) tbScale = 0.125f;
                eng->tbGainCur = tbScale;
            }
        }

        /* Paket G / Paket S.3: Bei Beatbox-Bypass perkussiven Anteil
         * latenzausgerichtet mit +0 dB Unity nach dem Stimmen-Mix
         * beimischen; sonst ggf. klassischen Transienten-Bypass. */
        if (bbActive && (activeVoices > 0 || gateWish == PL_POLY_GATE_FORCE_OPEN)) {
            for (ch = 0; ch < nCh; ch++)
                wet[ch] += bbP;
        } else if (tbE > 0.0f && activeVoices > 0) {
            const float tbScaled = tbR * tbScale;
            for (ch = 0; ch < nCh; ch++)
                wet[ch] = (1.0f - tbE) * wet[ch] + tbE * tbScaled;
        }

        /* WP-96 Teil B: optionaler, rein wet-seitiger Attack-Swell.
         * Nur nach Normierung und Beatbox-/TB-Merge, VOR PL_Mix; der
         * Dry-Anteil wird nie beruehrt. 4-ms-Duck bei Stimmlosigkeit,
         * Pluck oder Grain-Flush, danach smoothstep-Rampe ueber die
         * eingestellte Swell-Zeit. */
        if (swellActive) {
            const double sx = (double)((inValid & 1u) ? raw[0] : 0.0f);
            const double sx2 = sx * sx;
            int duck;
            double shaped;

            eng->swellInFast += eng->swellFastCoef
                              * (sx2 - eng->swellInFast);
            eng->swellInSlow += eng->swellSlowCoef
                              * (sx2 - eng->swellInSlow);
            if (eng->swellInFast < 1.0e-24) eng->swellInFast = 0.0;
            if (eng->swellInSlow < 1.0e-24) eng->swellInSlow = 0.0;
            if (eng->swellInFast > 4.0 * eng->swellInSlow
                && eng->swellInFast > 4.0e-4 && !eng->swellGotOnset) {
                eng->swellPluckLeft = swellPluckHold;
            }
            if (eng->swellPluckLeft > 0) eng->swellPluckLeft--;
            if (eng->swellFlushLeft > 0) eng->swellFlushLeft--;
            duck = (eng->detSeen && !eng->detVoiced)
                || (eng->swellPluckLeft > 0)
                || (eng->swellFlushLeft > 0);
            if (duck) {
                eng->swellPos -= swellDuckStep;
                if (eng->swellPos < 0.0) eng->swellPos = 0.0;
            } else {
                eng->swellPos += swellRiseStep;
                if (eng->swellPos > 1.0) eng->swellPos = 1.0;
            }
            shaped = eng->swellPos * eng->swellPos
                   * (3.0 - 2.0 * eng->swellPos);
            for (ch = 0; ch < nCh; ch++)
                wet[ch] *= (float)shaped;
        }
    *wetSq = wetSqLocal;
}

static void poly_process_frame(PL_PolyEngine* eng, int nV, int humActive)
{
    int v;
    int nActiveVoices = 1;
    (void)v;
        const float* voiceIn = eng->inFIFO[0];
        const float* voiceAudio = voiceIn;
        eng->fifoIdx = 0;
        /* WP-111: Basis-Faktoren VOR Transient-Bypass/LPC/Stimmen
         * aktualisieren, damit minActiveFactor und allowLowShelf den
         * aktuellen Frame sehen (keine Seiteneffekte auf die Audiofolge). */
        poly_update_frame_factors(eng, nV);

        /* Paket G: Beatbox-/Gesangs-Trennung VOR LPC und allen Stimmen;
         * bei Aktivierung pausiert der alte Transienten-Bypass. */
        if (eng->beatboxBypass != 0 && eng->bbSep != NULL
            && eng->bbPercRing != NULL && eng->bbPercRingSize > 0) {
            int motorDelay = poly_motor_delay(eng) + eng->lpcLookSamples;
            const int ringMask = eng->bbPercRingMask;
            int j;
            if (motorDelay < 0) motorDelay = 0;
            if (motorDelay > eng->bbPercRingSize - PL_POLY_FRAME_SIZE - 4)
                motorDelay = eng->bbPercRingSize - PL_POLY_FRAME_SIZE - 4;
            pl_beatbox_sep_process(eng->bbSep, eng->inFIFO[0],
                                   eng->bbHarm, eng->bbPerc,
                                   PL_POLY_FRAME_SIZE);
            for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                const int wIdx = (int)(eng->bbPercWritePos
                                       & (long long)ringMask);
                const int rIdx = (int)((eng->bbPercWritePos
                                        - (long long)motorDelay)
                                       & (long long)ringMask);
                eng->bbPercRing[wIdx] = eng->bbPerc[j];
                eng->bbPercFrame[j]   = eng->bbPercRing[rIdx];
                eng->bbPercWritePos++;
            }
            voiceIn = eng->bbHarm;
            eng->tbActive = 0;
        } else if (eng->tb != NULL) {
            int motorDelay;
            if (eng->motor == PL_VOICE_MOTOR_WSOLA) {
                float minF = 1.0f;
                int vv, any = 0;
                for (vv = 0; vv < nV; vv++) {
                    if (!pl_voice_pool_voice_needs_process(eng->pool, vv))
                        continue;
                    any = 1;
                    if (eng->frameFactor[vv] < minF)
                        minF = eng->frameFactor[vv];
                }
                if (!any)
                    minF = 1.0f;
                motorDelay = pl_wsola_effective_delay(eng->sampleRate,
                                                      (double)minF);
            } else {
                motorDelay = poly_motor_delay(eng);
            }
            motorDelay += eng->lpcLookSamples;
            pl_transient_bypass_set_enabled(
                eng->tb, PL_ATOMIC_LOAD_RLX(&eng->tbEnabled));
            eng->tbActive = pl_transient_bypass_push(
                eng->tb, eng->inFIFO[0], PL_POLY_FRAME_SIZE,
                eng->detVoiced, motorDelay, eng->tbRaw, eng->tbEnv);
        } else {
            eng->tbActive = 0;
        }

        /* WP-DPF-UI: Live-Telemetrie fuer den Engine X-Ray. Reine
         * Spiegelung bereits vorhandener Diagnosegroessen in entspannte
         * Atomics; keine Aenderung an Klang, Latenz oder Parametern. */
        {
            const int bbActive = (eng->beatboxBypass != 0
                                  && eng->bbSep != NULL);
            float tbPeak = 0.0f;
            if (!bbActive && eng->tbActive) {
                int j;
                for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                    const float a = fabsf(eng->tbEnv[j]);
                    if (a > tbPeak)
                        tbPeak = a;
                }
            }
            PL_ATOMIC_STORE_RLX(&eng->uiBbHarmRms,
                bbActive ? (float)poly_frame_rms(eng->bbHarm,
                                                 PL_POLY_FRAME_SIZE) : 0.0f);
            PL_ATOMIC_STORE_RLX(&eng->uiBbPercRms,
                bbActive ? (float)poly_frame_rms(eng->bbPerc,
                                                 PL_POLY_FRAME_SIZE) : 0.0f);
            PL_ATOMIC_STORE_RLX(&eng->uiTbEnvPeak, tbPeak);
            PL_ATOMIC_STORE_RLX(&eng->uiAgcGain, eng->agcGain);
        }

        /* Gemeinsame LPC-Analyse: EINMAL je Frame und Kanal, sobald
         * mindestens eine klingende Stimme sie braucht. Bedingung exakt wie
         * in den Stimmenpfaden (PRESERVE inkl. Vorlauf und Blende). Damit
         * faellt die Schaetzung von N je Stimme auf 1 je Verbund; bei
         * "Formant aus" aller Stimmen laeuft sie gar nicht. */
        {
            PL_LpcShared* lpcShared =
                pl_voice_pool_get_lpc_shared(eng->pool);
            const int modePreserve = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(
                eng->formantMode);
            /* WP-75: "entfernen" braucht dieselbe Analyse (Whitening) -
             * ohne sie waere der Modus wirkungslos. */
            const int modeRemove = (eng->formantMode
                == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
            /* Im Phase Vocoder wird keine LPC-Analyse benoetigt (er nutzt
             * Cepstrum auf der UI/Engine); Analyse-Last dort sparen. */
            if (lpcShared != NULL
                && eng->motor != PL_VOICE_MOTOR_VOCODER) {
                /* WP-111: Low-Shelf nur bei Down-Pitch/unisono (0 bei
                 * Up-Pitch, damit der -9-dB-Deckel entfaellt). */
                int anyActive = 0;
                int allowShelf = 0;
                int vv;
                for (vv = 0; vv < nV; vv++) {
                    if (!pl_voice_pool_voice_needs_process(eng->pool, vv))
                        continue;
                    anyActive = 1;
                    if (eng->frameFactor[vv] < 0.995f)
                        allowShelf = 1;
                }
                if (!anyActive)
                    allowShelf = 1;
                pl_lpc_shared_set_allow_low_shelf(lpcShared, allowShelf);
                if (eng->detSeen) {
                    pl_lpc_shared_set_source_f0(lpcShared,
                                                (double)eng->detF0,
                                                eng->detVoiced ? 1 : 0);
                }
                {
                    int anyNeed = 0;
                    for (vv = 0; vv < nV; vv++) {
                        PL_Voice* vv_vo =
                            pl_voice_pool_get_voice(eng->pool, vv);
                        if (vv_vo == NULL)
                            continue;
                        if (!pl_voice_pool_voice_needs_process(eng->pool, vv))
                            continue;
                        if (modePreserve || modeRemove
                            || vv_vo->formantWarm != 0
                            || vv_vo->formantBlend < 1.0f) {
                            anyNeed = 1;
                            break;
                        }
                    }
                    if (anyNeed) {
                        const float* sin[1];
                        sin[0] = voiceIn;
                        pl_lpc_shared_process(lpcShared, sin, 1,
                                              PL_POLY_FRAME_SIZE);
                    }
                }
            }
        }

        /* WP-111: optionaler +6,7-ms-Lookahead fuer die Stimmen: Analyse
         * laeuft auf dem unverzoegerten voiceIn, Motoren sehen das um
         * lpcLookSamples verzoegerte Signal. Bei 0 bit-identisch (kein Copy). */
        if (eng->lpcLookSamples > 0 && eng->lpcLookRing != NULL) {
            const int L = eng->lpcLookSamples;
            int j;
            for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                const int wIdx = eng->lpcLookPos & PL_POLY_LPC_LOOK_MASK;
                const int rIdx = (eng->lpcLookPos - L) & PL_POLY_LPC_LOOK_MASK;
                const float inS = voiceIn[j];
                eng->lpcLookRing[wIdx] = inS;
                eng->lpcLookAudio[j] = eng->lpcLookRing[rIdx];
                eng->lpcLookPos = (eng->lpcLookPos + 1)
                                  & PL_POLY_LPC_LOOK_MASK;
            }
            voiceAudio = eng->lpcLookAudio;
        }

        {
            const int nnVoiced = (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0;
            pl_voice_pool_set_nn_voiced(eng->pool, nnVoiced);
        }

        /* Alle vorallokierten Stimmen erhalten denselben Frame ->
           sample-genaue Synchronitaet und identische Latenz. */
        /* WP-110: aktive Stimmenzahl fuer die sanfte Hauch-Skalierung. */
        nActiveVoices = 0;
        {
            int ca;
            for (ca = 0; ca < nV; ca++) {
                if (pl_voice_pool_voice_needs_process(eng->pool, ca))
                    nActiveVoices++;
            }
            if (nActiveVoices < 1)
                nActiveVoices = 1;
        }
        /* WP-112: pro Frame die gueltigen Post-WSOLA-Leaderpuffer leeren. */
        for (v = 0; v < PL_MAX_VOICES; ++v)
            eng->wsolaLeaderValid[v] = 0;
        for (v = 0; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            const float frameF = eng->frameFactor[v];
            if (vo == NULL)
                continue;
            /* Reine IDLE-Stimmen rechnen KEINEN FFT-Frame (Hauptlast-
               Reduktion). Primende Stimmen rechnen weiter (sie primen
               sich ueber ein Frame pro Hop selbst vor). */
            if (!pl_voice_pool_voice_needs_process(eng->pool, v))
                continue;
            /* Audit E / P1.5: nur der aktive Motor ist allokiert. Fehlt sein
             * Handle (Allokationsfehler), bleibt die Stimme stumm - ein
             * Rueckfall auf einen nicht allokierten Vocoder gibt es nicht. */
            {
                const void* motorHandle = NULL;
                if (eng->motor == PL_VOICE_MOTOR_PSOLA)
                    motorHandle = vo->psola;
                else if (eng->motor == PL_VOICE_MOTOR_PSYNC)
                    motorHandle = vo->psync;
                else if (eng->motor == PL_VOICE_MOTOR_WSOLA)
                    motorHandle = vo->wsola;
                else if (eng->motor == PL_VOICE_MOTOR_MULTIRES)
                    motorHandle = vo->multires;
                else
                    motorHandle = vo->engine;
                if (motorHandle == NULL)
                    continue;
            }

            /* WP-101b: 4-ms-Halbkosinus-Eingangsblende fuer frisch
             * gestartete/zurueckgesetzte Stimmen. 0 ms Zusatzlatenz,
             * 0 % Dauer-CPU nach 4 ms. Die gemeinsame LPC-Analyse oben
             * laeuft bewusst weiter auf dem ungeblendeten Eingang.
             *
             * Nur bei LIVE-Signal scharf schalten: Lag im vorigen Frame
             * kein Signal (Kaltstart, Sample-0-Impuls, Taste vor dem
             * Gesang), gibt es keinen 0->Signal-Sprung; die Blende wird
             * sofort als durchgelaufen markiert. Das erhaelt die
             * Bit-Identitaet aller Stille-Start-/Impuls-Tests. */
            const float* vIn = voiceAudio;
            float vInFadeBuf[PL_POLY_FRAME_SIZE];
            if (vo->inFadeLen > 0 && vo->inFadePos == 0
                && eng->prevFramePeak <= 1.0e-4f) {
                /* Kein 0->Signal-Sprung im vorigen Frame: Kaltstart aus
                 * der Stille (oder Sample-0-Impuls). Die Blende waere hier
                 * wirkungslos und wuerde nur die Flanke des ersten Frames
                 * versteilern. */
                vo->inFadePos = vo->inFadeLen;
            }
            if (vo->inFadeLen > 0 && vo->inFadePos < vo->inFadeLen) {
                const int flen = vo->inFadeLen;
                int fi;
                for (fi = 0; fi < PL_POLY_FRAME_SIZE; ++fi) {
                    if (vo->inFadePos < flen) {
                        const float ph = (float)vo->inFadePos / (float)flen;
                        const float w = 0.5f - 0.5f
                            * cosf(3.14159265358979323846f * ph);
                        vInFadeBuf[fi] = voiceAudio[fi] * w;
                        vo->inFadePos++;
                    } else {
                        vInFadeBuf[fi] = voiceAudio[fi];
                    }
                }
                vIn = vInFadeBuf;
            }

            /* WP-98: Formant-Spreizung je Stimme an beide Pfade melden.
             * Ausserhalb der Humanize-Aktivierung immer exakt 1.0, damit
             * kein alter Versatz stehen bleibt. */
            {
                const float fSpread = PL_ATOMIC_LOAD_RLX(
                    &eng->humFormantSpreadPct);
                const float fScale = (humActive && fSpread > 1.0e-4f)
                    ? pl_humanize_voice_formant_scale(eng->humanize, v)
                    : 1.0f;
                pl_voice_pool_set_voice_formant_scale(eng->pool, v,
                                                      fScale);
            }

            if (eng->motor == PL_VOICE_MOTOR_PSOLA && vo->psola != NULL) {
                PL_PolyMotorOps ops;
                float period = 0.0f;
                ops.directHandle  = vo->psola;
                ops.lpcHandle     = vo->psolaLpc;
                ops.reset         = motor_reset_psola;
                ops.processDirect = motor_direct_psola;
                ops.processLpc    = motor_lpc_psola;
                if (eng->detVoiced && eng->detF0 > 0.0f)
                    period = (float)(eng->sampleRate / (double)eng->detF0);
                poly_process_voice_lpc_motor(eng, vo, &ops, vIn, frameF,
                                             period, v, nActiveVoices);
            } else if (eng->motor == PL_VOICE_MOTOR_PSYNC
                       && vo->psync != NULL) {
                PL_PolyMotorOps ops;
                float period = 0.0f;
                ops.directHandle  = vo->psync;
                ops.lpcHandle     = vo->psyncLpc;
                ops.reset         = motor_reset_psync;
                ops.processDirect = motor_direct_psync;
                ops.processLpc    = motor_lpc_psync;
                if (eng->detVoiced && eng->detF0 > 0.0f)
                    period = (float)(eng->sampleRate / (double)eng->detF0);
                poly_process_voice_lpc_motor(eng, vo, &ops, vIn, frameF,
                                             period, v, nActiveVoices);
            } else if (eng->motor == PL_VOICE_MOTOR_WSOLA
                       && vo->wsola != NULL) {
                PL_PolyMotorOps ops;
                ops.directHandle  = vo->wsola;
                ops.lpcHandle     = vo->wsolaLpc;
                ops.reset         = motor_reset_wsola;
                ops.processDirect = motor_direct_wsola;
                ops.processLpc    = motor_lpc_wsola;
                poly_process_voice_lpc_motor(eng, vo, &ops, vIn, frameF,
                                             0.0f, v, nActiveVoices);
            } else if (eng->motor == PL_VOICE_MOTOR_MULTIRES
                       && vo->multires != NULL) {
                PL_PolyMotorOps ops;
                ops.directHandle  = vo->multires;
                ops.lpcHandle     = vo->multiresLpc;
                ops.reset         = motor_reset_multires;
                ops.processDirect = motor_direct_multires;
                ops.processLpc    = motor_lpc_multires;
                poly_process_voice_lpc_motor(eng, vo, &ops, vIn, frameF,
                                             0.0f, v, nActiveVoices);
            } else if (eng->motor == PL_VOICE_MOTOR_VOCODER
                       && vo->engine != NULL) {
                /* WP-90b: erkannten Grundton an die Cepstrum-Formant-Stufe
                 * geben (pitch-adaptive Geometrie). 0,0 bei unvoiced ->
                 * bit-identische feste Geometrie. */
                sparta_pitchShift_setDetectedF0(
                    vo->engine,
                    (eng->detVoiced && eng->detF0 > 0.0f)
                        ? eng->detF0 : 0.0f);
                /* WP-113: Voice Character im Phase Vocoder. Effektstaerke
                 * exakt wie im LPC-Residual-Pfad (Humanize Amount * Voice
                 * Character), nur bei Formant Preserve/Flat. Bei 0 % bleibt
                 * jede Stufe ein bit-identischer Bypass. */
                {
                    const float humAmt =
                        PL_ATOMIC_LOAD_RLX(&eng->humAmount);
                    const float vcPct =
                        PL_ATOMIC_LOAD_RLX(&eng->humVoiceCharPct);
                    const float effVc = humAmt * (vcPct * 0.01f);
                    const int vcSlotOk =
                        (v >= 0 && v < PL_MAX_VOICES);
                    const int vcModeActive =
                        (eng->formantMode
                             == SPARTA_PITCH_SHIFT_FORMANT_PRESERVE
                         || eng->formantMode
                             == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
                    const int vcActive =
                        (effVc > 1.0e-5f && vcSlotOk && vcModeActive) ? 1 : 0;
                    if (vcActive) {
                        float targetF0 = 220.0f * frameF;
                        int vcVoiced;
                        PL_HumanizeChar hc = { 0.0f, 0.0f, 0.0f };
                        float tiltDb, breathGain;
                        uint32_t slotSeed;

                        if (!eng->voiceCharWasActive[v])
                            pl_voice_char_reset(&eng->voiceChar[v]);
                        if (eng->detVoiced && eng->detF0 > 20.0f) {
                            targetF0 = eng->detF0 * frameF;
                        } else if (vo->note >= 0 && vo->note <= 127) {
                            targetF0 = 440.0f * powf(2.0f,
                                ((float)vo->note - 69.0f) / 12.0f);
                        }
                        vcVoiced =
                            (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0;
                        if (eng->humanize != NULL)
                            pl_humanize_voice_char(eng->humanize, v, &hc);
                        tiltDb = pl_voice_char_tilt_db(effVc, targetF0,
                                                       hc.tiltNorm);
                        breathGain = pl_voice_char_breath_gain(
                            effVc, targetF0, nActiveVoices, hc.breathAmt);
                        slotSeed = 0x9E3779B9u
                            ^ (uint32_t)(v + 1) * 0x85EBCA6Bu;
                        sparta_pitchShift_setVoiceChar(
                            vo->engine, effVc, tiltDb, breathGain,
                            vcVoiced, slotSeed);
                        sparta_pitchShift_apply(
                            vo->engine, frameF, PL_POLY_FRAME_SIZE,
                            (float*)vIn, eng->voiceFrame[0]);
                        pl_voice_char_process_post_audio(
                            &eng->voiceChar[v], eng->voiceFrame[0],
                            PL_POLY_FRAME_SIZE, effVc, targetF0,
                            vcVoiced, hc.gritAmt);
                        eng->voiceCharWasActive[v] = 1;
                    } else {
                        sparta_pitchShift_setVoiceChar(
                            vo->engine, 0.0f, 0.0f, 0.0f, 0, 0u);
                        if (vcSlotOk && eng->voiceCharWasActive[v]) {
                            pl_voice_char_reset(&eng->voiceChar[v]);
                            eng->voiceCharWasActive[v] = 0;
                        }
                        sparta_pitchShift_apply(
                            vo->engine, frameF, PL_POLY_FRAME_SIZE,
                            (float*)vIn, eng->voiceFrame[0]);
                    }
                }
            }

            memcpy(vo->outFIFO[0], eng->voiceFrame[0],
                   PL_POLY_FRAME_SIZE * sizeof(float));
            /* Engine lief seit dem letzten Reset -> Spaetere Reaktivierung
             * dieser Stimme braucht Priming (veraltete Puffer). */
            vo->ranSinceReset = 1;
            PL_ATOMIC_ADD_RLX(&eng->ctrFrames, 1ull);
        }

        /* WP-101b: Spitzenwert des ungeblendeten Eingangs dieses Frames
         * fuer die Startentscheidung der naechsten Stimme merken. */
        {
            float peak = 0.0f;
            int pi;
            for (pi = 0; pi < PL_POLY_FRAME_SIZE; ++pi) {
                const float a = fabsf(voiceIn[pi]);
                if (a > peak)
                    peak = a;
            }
            eng->prevFramePeak = peak;
        }
}

/* ------------------------------------------------------------------------- */
/*                              Verarbeitung                                 */
/* ------------------------------------------------------------------------- */

void pl_poly_engine_process(PL_PolyEngine* eng,
                            const float* const* in,
                            float* const* out,
                            int nCh, int nSamples)
{
    int s, ch, v;
    int nV;
    int nProc;
    int gateWish;
    int humActive = 0;
    int swellActive = 0;
    double swellDuckStep = 0.0;
    double swellRiseStep = 1.0;
    int swellPluckHold = 0;

    if (eng == NULL || eng->pool == NULL || eng->mix == NULL || !eng->prepared)
        return;

    if (nCh < 1) nCh = 1;
    if (nCh > PL_MAX_CHANNELS) nCh = PL_MAX_CHANNELS;
    /* Wirksame Stimmenzahl (WP-46 Schritt 2): min(maxVoices, Obergrenze).
     * Im neutralen Default exakt maxVoices -> unveraendertes Verhalten. */
    nV = pl_voice_pool_get_effective_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES) nV = PL_MAX_VOICES;
    /* Audit D1: Stimmen jenseits von maxVoices, die noch klickfrei
     * ausblenden, werden mitverarbeitet/gemischt (sonst identisch nV). */
    nProc = pl_voice_pool_process_limit(eng->pool);
    if (nProc > PL_MAX_VOICES) nProc = PL_MAX_VOICES;
    if (nProc < nV) nProc = nV;

    /* Gate-Wunsch einmal pro Block lesen (atomar, kein Lock). */
    gateWish = PL_ATOMIC_LOAD_RLX(&eng->gateOverride);

    swellActive = poly_prepare_block_swell(eng, &swellDuckStep,
                                           &swellRiseStep,
                                           &swellPluckHold);

    /* WP-92: Alter der Portamento-History einmal pro Block fortschreiben
     * (LEGATO-Fenster und 40-ms-Akkordcluster). Kein Lock, keine Allokation. */
    if (eng->sampleRate > 0.0 && nSamples > 0)
        pl_voice_pool_tick_recent(eng->pool,
            (float)((double)nSamples * 1000.0 / eng->sampleRate));

    /* Multi-Res Split-Frequenz blockgranular auf den Voice-Pool uebertragen
     * (allokationsfrei; Frueh-Ausstieg im Pool bei unveraendertem Wert). */
    pl_voice_pool_set_multires_split_hz(eng->pool,
                                        PL_ATOMIC_LOAD_RLX(&eng->multiResSplitHz));

    poly_update_block_counters(eng, nProc);

    /* Mod-Wheel (CC1) blockgranular glaetten (tau ~ 20 ms). */
    {
        const float modTgt = PL_ATOMIC_LOAD_RLX(&eng->modWheelTarget);
        if (eng->sampleRate > 0.0 && nSamples > 0) {
            const float coef = 1.0f - expf(-(float)nSamples
                                           / (0.020f * (float)eng->sampleRate));
            eng->modWheelCur += coef * (modTgt - eng->modWheelCur);
            if (modTgt == 0.0f && eng->modWheelCur < 1e-6f)
                eng->modWheelCur = 0.0f;
        } else {
            eng->modWheelCur = modTgt;
        }
    }

    humActive = poly_step_block_humanize(eng, nProc, nSamples);

    /* WP-118: Unified Pitch Snap/Pull-Tracker einmal pro Block vor den
     * Stimm-Faktor-Updates fortschreiben. */
    poly_update_pitch_snap_state(eng, nSamples);

    poly_track_voice_factors(eng, nProc);

    /* WP-100: Unison-Reconciler (Fill und Top-up). Laeuft nur ohne
     * Harmony-Panning (MIDI Poly / MIDI Mono) und ist in Off (1x) O(1). */
    if (eng->harmonyPanActive == 0) {
        const float dtMs = (eng->sampleRate > 0.0)
            ? (1000.0f * (float)nSamples / (float)eng->sampleRate) : 2.67f;
        const uint16_t trigMask = pl_voice_pool_reconcile_unison(
            eng->pool, dtMs, PL_ATOMIC_LOAD_RLX(&eng->unisonMonoMode), 0);
        if (trigMask != 0u && eng->humanize != NULL) {
            int hv;
            for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES && hv < PL_MAX_VOICES;
                 ++hv)
                if (trigMask & (uint16_t)(1u << hv))
                    pl_humanize_trigger_voice(eng->humanize, hv);
        }
    }

    /* Pan-Positionen pro Block nach Tonhoehe neu verteilen (der Pool glaettet
       sie sampleweise ~100 ms, damit bestehende Stimmen nicht springen). */
    refresh_pans(eng, nProc);

    for (s = 0; s < nSamples; s++) {
        float wet[PL_MAX_CHANNELS];
        float raw[PL_MAX_CHANNELS];
        unsigned inValid = 0u;
        float wetSq = 0.0f;

        /* In-place-Snapshot (WICHTIG): Der Host-Wrapper darf in[ch] == out[ch]
           uebergeben (in-place). Sobald unten out[ch][s] geschrieben wird, ist
           in[ch][s] unbrauchbar (Kanal 1 wuerde dann den bereits
           ueberschriebenen Ausgang von Kanal 0 lesen). Deshalb werden die
           Rohwerte ALLER Kanaele VOR dem ersten Output-Write lokal gesichert
           und danach ausschliesslich aus diesem Snapshot gespeist: Input-FIFO,
           Quadratsumme/Detektion, Dry-Push in den Dry-Ring und
           Kanal-Auffuellung. Das Plugin ist MONO-INTERN: liegt kein eigener
           Eingang fuer einen Kanal vor, wird aus in[0] (input_1)
           dupliziert; input_2 bleibt reines Steuersignal. Keine Allokation,
           kein API- oder Verhaltensunterschied bei getrennten Puffern. */
        for (ch = 0; ch < nCh; ch++) {
            const float* src = (in[0] != NULL) ? in[0] : in[ch];
            if (src != NULL) {
                raw[ch] = pl_poly_sanitize(src[s]);
                inValid |= (1u << ch);
            } else {
                raw[ch] = 0.0f;
            }
        }

        /* Input aus dem Snapshot in den gemeinsamen Mono-FIFO laden.
         * WP-96 Teil A: Bei aktivem Detector Sync wird NUR dieses Mono-Sample
         * um syncDelaySamples verzoegert; Detektor und Dry-Push bleiben auf
         * dem unverzoegerten Signal. Bei 0 ist der Zweig bit-identisch. */
        if (eng->syncDelaySamples > 0 && eng->syncRing != NULL) {
            float fifoSample = 0.0f;
            int wIdx, rIdx;
            if (inValid & 1u)
                fifoSample = raw[0];
            else if (nCh > 1 && (inValid & 2u))
                fifoSample = raw[1];
            wIdx = (int)(eng->syncWritePos & (long long)eng->syncRingMask);
            rIdx = (int)((eng->syncWritePos
                          - (long long)eng->syncDelaySamples)
                         & (long long)eng->syncRingMask);
            eng->syncRing[wIdx] = fifoSample;
            fifoSample = eng->syncRing[rIdx];
            eng->syncWritePos++;
            eng->inFIFO[0][eng->fifoIdx] = fifoSample;
        } else if (inValid & 1u) {
            eng->inFIFO[0][eng->fifoIdx] = raw[0];
        } else if (nCh > 1 && (inValid & 2u)) {
            eng->inFIFO[0][eng->fifoIdx] = raw[1];
        }

        /* Envelope aller Stimmen um ein Sample fortschreiten. */
        pl_voice_pool_tick(eng->pool);

        /* Rohsumme aller klingenden Noten (inkl. Dekorrelation + Pan).
           Es gibt keine Carrier-Stimme mehr; jede Stimme ist eine Note. */
        for (ch = 0; ch < nCh; ch++)
            wet[ch] = 0.0f;

        for (v = 0; v < nProc; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            if (vo == NULL)
                continue;
            /* Reine IDLE-Stimmen werden vollstaendig uebersprungen: kein
               Allpass-Update, kein Gain, keine Pan-Aktualisierung. */
            if (!pl_voice_pool_voice_needs_process(eng->pool, v))
                continue;
            {
                const float vRaw0 = vo->outFIFO[0][eng->fifoIdx];
                float vRaw = vRaw0;
                /* WP-82: Nur bei aktivem Humanizing wird der Stimmen-Rohwert
                 * durch die Delay-Line und den Mikro-Pegel gefuehrt. Bei
                 * amount == 0 laeuft exakt der Originalausdruck. */
                if (humActive) {
                    vRaw = pl_humanize_process_sample(eng->humanize, v, vRaw0)
                         * pl_humanize_voice_gain(eng->humanize, v);
                }
                for (ch = 0; ch < nCh; ch++)
                    wet[ch] += pl_voice_pool_voice_sample(eng->pool, v, ch,
                                                          vRaw);
            }
        }

        {
            int dryOvActive = 0;
            float dryOvValue = 0.0f;
            if (eng->dryOverride != NULL && s < eng->dryOverrideLen) {
                dryOvActive = 1;
                dryOvValue = pl_poly_sanitize(eng->dryOverride[s]);
            }
            poly_mix_sample_agc_swell(eng, nCh, wet, raw, inValid,
                                      gateWish, &wetSq, swellActive,
                                      swellDuckStep, swellRiseStep,
                                      swellPluckHold,
                                      dryOvActive, dryOvValue);
        }

        /* Dry/Wet-Mischung, Wet-Gate und Limiter ueber PL_Mix (WP-26/S5b).
           Dry-Quelle ist der ROHWERT-Snapshot von input_1 (bereits oben per
           pl_mix_push eingereiht); das Gate haengt ausschliesslich vom
           Notenzustand ab (offen, solange eine Stimme klingt bzw. gehalten
           wird). Dry wird nie gemutet; es kommt latenzausgeglichen 1:1 auf
           beiden Kanaelen durch. */
        {
            int gateOpen;

            /* WP-46 Schritt 2: Gate-Wunsch von aussen. NEUTRAL (Default) leitet
             * das Gate unveraendert aus dem Notenzustand ab; OPEN/CLOSED
             * erzwingen es. Die Blende (10 ms) kommt aus pl_mix, es gibt keine
             * zweite Konstante. Der Dry-Anteil ist davon nie betroffen. */
            if (gateWish == PL_POLY_GATE_FORCE_OPEN)
                gateOpen = 1;
            else if (gateWish == PL_POLY_GATE_FORCE_CLOSED)
                gateOpen = 0;
            else if (gateWish == PL_POLY_GATE_FROM_VOICED)
                gateOpen = (eng->detVoiced != 0) ? 1 : 0;
            else
                gateOpen = (pl_voice_pool_active_count(eng->pool) > 0) ? 1 : 0;

            pl_mix_tick(eng->mix, gateOpen);
            for (ch = 0; ch < nCh; ch++) {
                if (out[ch] != NULL)
                    out[ch][s] = pl_mix_mix_ch(eng->mix, ch, wet[ch]);
            }
        }

        /* Wet-RMS fuer UI/Diagnose mitschreiben. */
        eng->lastWetRms += eng->agcCoef * (wetSq - eng->lastWetRms);

        /* FIFO/Hop fortschreiten. */
        eng->fifoIdx++;
        if (eng->fifoIdx >= PL_POLY_FRAME_SIZE)
            poly_process_frame(eng, nProc, humActive);
    }

    /* WP-92 (Follow-up): Live-Telemetrie NACH dem Block. Der Piano-Roll zeigt
     * damit den tatsaechlich anliegenden (ggf. gleitenden) Faktor statt des
     * gesprungenen Ziels; Idle/Priming/Stealing melden 0. */
    for (v = 0; v < nProc; v++) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        if (vo == NULL)
            continue;
        if (vo->state == PL_VOICE_IDLE || vo->state == PL_VOICE_PRIMING
            || vo->state == PL_VOICE_STEALING)
            vo->appliedFactor = 0.0f;
        else
            vo->appliedFactor =
                pl_voice_pool_get_smoothed_factor(eng->pool, v);
    }

    /* Pro-Stimme-Vibrato-LFO deterministisch um nSamples fortschreiben. */
    if (eng->sampleRate > 0.0 && nSamples > 0) {
        const double twoPi = 2.0 * 3.14159265358979323846;
        for (v = 0; v < PL_MAX_VOICES; v++) {
            const double hz = 5.0 + 0.08 * (double)v;
            eng->lfoPhase[v] += twoPi * hz * (double)nSamples / eng->sampleRate;
            if (eng->lfoPhase[v] >= twoPi)
                eng->lfoPhase[v] = fmod(eng->lfoPhase[v], twoPi);
        }
    }

    /* WP-96: Onset-Merker gilt nur fuer den gerade verarbeiteten Block. */
    eng->swellGotOnset = 0;

    /* WP-114: Der Dry-Override gilt genau fuer diesen process()-Aufruf. */
    eng->dryOverride = NULL;
    eng->dryOverrideLen = 0;
}

/* ------------------------------------------------------------------------- */
/*                              Diagnose                                     */
/* ------------------------------------------------------------------------- */

int pl_poly_engine_active_voices(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? pl_voice_pool_active_count(eng->pool) : 0;
}

int pl_poly_engine_voice_note(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return -1;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->note : -1;
}

int pl_poly_engine_voice_state(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return PL_VOICE_IDLE;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->state : PL_VOICE_IDLE;
}

float pl_poly_engine_voice_factor(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return 0.0f;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    if (vo == NULL)
        return 0.0f;
    if (vo->state == PL_VOICE_IDLE || vo->state == PL_VOICE_PRIMING)
        return 0.0f;
    return vo->appliedFactor;
}

int pl_poly_engine_voice_direct_active(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return 0;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->directWasRun : 0;
}

float pl_poly_engine_voice_gain(const PL_PolyEngine* eng, int v)
{
    PL_Voice* vo;
    if (eng == NULL)
        return 0.0f;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->gain : 0.0f;
}

float pl_poly_engine_voice_pan(const PL_PolyEngine* eng, int v, int ch)
{
    PL_Voice* vo;
    if (eng == NULL || ch < 0 || ch >= PL_MAX_CHANNELS)
        return 0.0f;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->panGain[ch] : 0.0f;
}

float pl_poly_engine_voice_smoothed_factor(const PL_PolyEngine* eng, int v)
{
    if (eng == NULL)
        return 1.0f;
    return pl_voice_pool_get_smoothed_factor(eng->pool, v);
}

float pl_poly_engine_last_wet_rms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? sqrtf(eng->lastWetRms + 1e-12f) : 0.0f;
}

float pl_poly_engine_gate_gain(const PL_PolyEngine* eng)
{
    if (eng == NULL || eng->mix == NULL)
        return 0.0f;
    return pl_mix_gate_gain(eng->mix);
}

float pl_poly_engine_bb_harm_rms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->uiBbHarmRms) : 0.0f;
}

float pl_poly_engine_bb_perc_rms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->uiBbPercRms) : 0.0f;
}

float pl_poly_engine_agc_gain(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->uiAgcGain) : 1.0f;
}

float pl_poly_engine_tb_env_peak(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->uiTbEnvPeak) : 0.0f;
}

float pl_poly_engine_voice_burst_gain(const PL_PolyEngine* eng, int voice)
{
    PL_Voice* vo;
    if (eng == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 1.0f;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, voice);
    if (vo == NULL || vo->lpc == NULL)
        return 1.0f;
    return (float)pl_lpc_get_burst_gain((const PL_Lpc*)vo->lpc);
}

void pl_poly_engine_get_counters(const PL_PolyEngine* eng,
                                 PL_PolyVoiceCounters* out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (eng == NULL)
        return;
    out->voicesProcessed   = PL_ATOMIC_LOAD_RLX(&eng->ctrProcessed);
    out->voicesSkippedIdle = PL_ATOMIC_LOAD_RLX(&eng->ctrSkipped);
    out->voicePrimeBlocks  = PL_ATOMIC_LOAD_RLX(&eng->ctrPrimeBlocks);
    out->voiceFrames       = PL_ATOMIC_LOAD_RLX(&eng->ctrFrames);
}

int pl_poly_engine_get_formant_diag(const PL_PolyEngine* eng, float* srcK,
                                    float* nnK, int maxK, float* factorOut)
{
    if (eng == NULL || eng->pool == NULL)
        return 0;
    return pl_voice_pool_get_formant_diag(eng->pool, srcK, nnK, maxK,
                                          factorOut);
}

int pl_poly_engine_get_formant_src_diag(const PL_PolyEngine* eng, float* srcK,
                                        int maxK, float* factorOut,
                                        long long* timeOut, int* activeOut)
{
    if (eng == NULL || eng->pool == NULL) {
        if (factorOut != NULL) *factorOut = 1.0f;
        if (timeOut != NULL) *timeOut = 0;
        if (activeOut != NULL) *activeOut = 0;
        return 0;
    }
    return pl_voice_pool_get_formant_src_diag(eng->pool, srcK, maxK, factorOut,
                                              timeOut, activeOut);
}

int pl_poly_engine_compute_formant_nn_diag(const PL_PolyEngine* eng,
                                           const float* srcK, int nSrcK,
                                           float factor, long long lpcTime,
                                           int lpcActive, float* nnK,
                                           int maxNnK)
{
    if (eng == NULL || eng->pool == NULL)
        return 0;
    return pl_voice_pool_compute_formant_nn_diag(eng->pool, srcK, nSrcK, factor,
                                                 lpcTime, lpcActive, nnK,
                                                 maxNnK);
}
