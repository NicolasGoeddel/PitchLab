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
#include "pl_lpc.h"      /* WP-61: Anregung/Klangkoerper (Formant-Erhalt) */

#include <stdlib.h>
#include <string.h>
#include <math.h>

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

/* Limiter-Schwelle -0.3 dBFS (linear). */
#define PL_LIMIT_DB        ( -0.3f )
#define PL_SQRT2           ( 1.41421356f )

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
#define PL_POLY_JUMP_CONFIRM_FRAMES ( 3 )

/* Nach so vielen aufeinanderfolgenden "unvoiced"-Frames gilt eine echte Pause:
 * die gemerkte Tonhoehe (heldDetF0) verfaellt, damit der naechste Attack NICHT
 * gegen eine veraltete Vor-Pausen-Tonhoehe geprueft wird (sonst blieb bei einem
 * Oktavsprung der alte Pitch-Faktor fuer ~3 Frames stehen = hoerbarer Bug).
 * Innerhalb von laufendem Gesang (kein unvoiced) bleibt der Schutz aktiv. */
#define PL_POLY_UNVOICED_RESET_FRAMES ( 4 )

/* Fix (WP-48): Laenge der Umschaltblende zwischen Direktpfad und LPC-/Formant-
 * Ausgang. 15 ms: kurz genug, um nicht als langes Ueberblenden zweier Klaenge
 * hoerbar zu sein, lang genug, dass der sonst hoerbare Sprung (Klick, Burst)
 * verschwindet. Beide Quellen liegen mit derselben PSOLA-Latenz an. */
#define PL_POLY_FORMANT_BLEND_MS ( 20.0 )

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
 * einmalig an pl_lpc_match_level uebergeben. Die Blende startet damit
 * pegelgleich.
 *
 * Messung an psola_formant_switch (IGNORE->PRESERVE, +7 HT, 110 Hz):
 *   Vorlauf 200 ms, ohne Pegel-Einmessung -> Loch -7,00 dB (FAIL)
 *   Vorlauf 200 ms, mit Pegel-Einmessung  -> Loch -3,40 dB (PASS, Grenze -5;
 *                                            Rest ist das Korn-Raster des
 *                                            Signals selbst, das auch im
 *                                            Direktpfad +-2 dB schwankt)
 *   Vorlauf 600 ms (zurueckgenommen)      -> Loch -1,97 dB */
#define PL_POLY_FORMANT_WARM_MS ( 200.0 )

struct PL_PolyEngine {
    PL_VoicePool* pool;
    double sampleRate;
    int    nChannels;
    int    prepared;

    /* Engine-Konfiguration (FFT/Oversampling) der Stimmen. Default 4096/4;
     * im Produktionsbetrieb fest, fuer Tests/Re-Init konfigurierbar. */
    int    fftSize;
    int    osamp;
    int    motor;   /* WP-48b: 0=Vocoder, 1=PSOLA, 2=PSYNC */
    int    psyncWindowMs; /* dritter Motor: Fensterobergrenze in ms */

    /* gemeinsamer Input-FIFO/Hop */
    float  inFIFO[PL_MAX_CHANNELS][PL_POLY_FRAME_SIZE];
    int    fifoIdx;
    float  voiceFrame[PL_MAX_CHANNELS][PL_POLY_FRAME_SIZE]; /* Scratch pro Voice */

    /* Parameter */
    PL_ATOMIC_INT   mixMode;
    PL_ATOMIC_FLOAT dryWet;          /* 0..1 (1 = 100% wet) */
    PL_ATOMIC_FLOAT spread;          /* pro Block in refresh_pans gelesen */
    PL_ATOMIC_INT   refMode;
    float  a4;
    int    fixedReferenceNote; /* Fixed-Modus: Referenz-Note (Default 69) */
    float  detF0;
    int    detVoiced;
    float  heldDetF0;          /* zuletzt akzeptierte plausible f0 */
    int    heldDetValid;
    int    detOctPend;         /* Bestaetigungszaehler Oktavsprung */
    int    unvoicedRun;        /* aufeinanderfolgende unvoiced-Frames (Pause) */
    int    attackSnap;         /* 1 = naechster Block: Faktor sofort setzen */
    float  glideMs;
    int    phaseLock;          /* WP-45-Modus 0=Aus..3=Traege, 4=Gebiet */
    int    formantMode;        /* WP-60: 0=Ignore, 1=Preserve, 2=Remove */
    double formantShift;       /* WP-62: 1.0=Erhalt, 0.0=wandert mit */
    double formantMix;         /* WP-70a: Praegestaerke 0..1          */
    int    lpcOrder;           /* WP-62-Rest: LPC-Ordnung 4..64       */
    PL_ATOMIC_FLOAT pitchOffsetSemis; /* globaler Halbton-Offset (alle Noten) */
    /* WP-46 Schritt 2: Gate-Wunsch von aussen (0 neutral, 1 offen, 2 zu).
     * Atomarer Spiegel: Control-Thread setzt, Audio-Pfad liest einmal pro
     * Block. Default 0 = heutiges Verhalten (aus den Stimmen ableiten). */
    PL_ATOMIC_INT   gateOverride;

    /* Auto-AGC (300 ms) */
    float  agcGain;
    float  inRmsSlow;
    float  wetRmsSlow;
    float  agcCoef;

    /* Dry/Wet-Mischung, Dry-Ring, Wet-Gate und Limiter (WP-26/S5b): eine
     * PL_Mix-Instanz ersetzt die frueher hier eingebaute Mischung und den
     * Peak-Limiter. Sie wird ausschliesslich im Sample-Pfad verwendet (keine
     * Allokation im Audio-Thread; Allokation nur in create/prepare). */
    PL_Mix* mix;

    /* Diagnose */
    float  lastWetRms;

    /* Allokationsfreie Stimmen-Laufzaehler (WP: Idle-Skip/Priming), atomar. */
    PL_ATOMIC_ULL ctrProcessed;
    PL_ATOMIC_ULL ctrSkipped;
    PL_ATOMIC_ULL ctrPrimeBlocks;
    PL_ATOMIC_ULL ctrFrames;
};

/* ------------------------------------------------------------------------- */
/*                                Helfer                                     */
/* ------------------------------------------------------------------------- */

/* Gemeldete Gruppenlaufzeit des Wet-Pfads.
 *
 * Quelle der Formel ist ausschliesslich pl_latency_samples() (PL_LATENCY_FRAME
 * + FFT, osamp- und kanalunabhaengig). Die Engine bezieht die FFT aus ihrer
 * TATSAECHLICH konfigurierten Groesse (eng->fftSize, Default PL_POLY_FFT_SIZE);
 * eine Konstante steht hier nicht mehr. */
static int poly_latency(const PL_PolyEngine* eng)
{
    int fft;
    if (eng != NULL && eng->motor == PL_VOICE_MOTOR_PSOLA)
        return pl_psola_nominal_latency(eng->sampleRate);
    if (eng != NULL && eng->motor == PL_VOICE_MOTOR_PSYNC)
        return pl_psync_nominal_latency(eng->psyncWindowMs, eng->sampleRate);
    fft = (eng != NULL && eng->fftSize > 0) ? eng->fftSize : PL_POLY_FFT_SIZE;
    return pl_latency_samples(fft);
}

/* Globaler Halbton-Offset (pitchSemitones) und Faktor-Grenzen. Diese Logik
 * stand frueher direkt am Ende von note_factor(); sie ist unveraendert
 * herausgezogen, damit der externe Override (WP-46 Schritt 5) exakt dieselbe
 * Offset-/Clamp-Behandlung bekommt. */
static float poly_apply_offset_and_clamp(const PL_PolyEngine* eng, double f)
{
    float off = PL_ATOMIC_LOAD_RLX(&eng->pitchOffsetSemis);
    if (isfinite(off) && off != 0.0f)
        f *= exp2((double)off / 12.0);

    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < SPARTA_PITCH_SHIFT_MIN_FACTOR)
        f = SPARTA_PITCH_SHIFT_MIN_FACTOR;
    if (f > SPARTA_PITCH_SHIFT_MAX_FACTOR)
        f = SPARTA_PITCH_SHIFT_MAX_FACTOR;
    return (float)f;
}

/* Note -> Pitch-Faktor gemaess pitchReference (Spezifikation G.2). */
static float note_factor(const PL_PolyEngine* eng, int note)
{
    double f = 1.0;

    if (note < 0)
        return 1.0f;

    switch (PL_ATOMIC_LOAD_RLX(&eng->refMode)) {
        case PL_POLY_REF_SNAP_TO_NOTE: {
            /* Hard-Tune: Ziel-Note exakt treffen (Intonation wird verworfen).
             * Ohne gueltige/plausible f0 wird KEIN Faktor aus dem A4-Bezug
             * (bzw. einem Clamp) gebildet -> neutral 1.0. Der Attack bleibt
             * damit auf der gehaltenen Tonhoehe statt "von ganz tief unten"
             * zu starten. */
            if (eng->detVoiced && eng->detF0 > 0.0f) {
                double fn = 440.0 * exp2(((double)note - 69.0) / 12.0);
                f = fn / (double)eng->detF0;
            } else {
                f = 1.0; /* Hold/neutral: keine ungueltige f0, kein Clamp */
            }
            break;
        }
        case PL_POLY_REF_FOLLOW_INPUT: {
            /* Intervall relativ zum NAECHSTEN Notenraster -> Intonation bleibt.
             * Die Audio-Referenz laeuft ueber den eigenen Modus REFERENCE, der
             * dort per Faktor-Override an dieser Notenmathematik vorbei geht;
             * MIDI_POLY kennt keinen per-Stimme-Audioreferenzpfad. */
            if (eng->detVoiced && eng->detF0 > 0.0f) {
                double refNote = 69.0
                    + floor(12.0 * log2((double)eng->detF0 / 440.0) + 0.5);
                f = exp2(((double)note - refNote) / 12.0);
            } else {
                f = 1.0; /* ohne Detection: neutral (kein Sprung ins Leere) */
            }
            break;
        }
        case PL_POLY_REF_FIXED_A4:
        default:
            /* Referenz-Note einstellbar (Default 69 = A4 -> bisheriges
             * Verhalten). Unabhaengig von der Detection. */
            f = (440.0 / (double)(eng->a4 > 0.0f ? eng->a4 : 440.0f))
                * exp2(((double)note - (double)eng->fixedReferenceNote) / 12.0);
            break;
    }

    return poly_apply_offset_and_clamp(eng, f);
}

/* Ziel-Faktor einer Stimme: externer Override (REFERENCE) oder
 * Notenmathematik. Ohne gueltigen Override ist das Ergebnis bit-identisch zu
 * note_factor(); der Override-Zweig benutzt dieselbe Offset-/Clamp-Logik. */
static float voice_target_factor_note(const PL_PolyEngine* eng,
                                      const PL_Voice* vo, int note)
{
    if (vo != NULL && vo->factorOverrideValid)
        return poly_apply_offset_and_clamp(eng, (double)vo->factorOverride);
    return note_factor(eng, note);
}

static float voice_target_factor(const PL_PolyEngine* eng, const PL_Voice* vo)
{
    return voice_target_factor_note(eng, vo, (vo != NULL) ? vo->note : -1);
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

    for (i = 0; i < count; i++) {
        float pos = 0.0f;
        if (count > 1 && (smax - smin) > 1e-4f)
            pos = 2.0f * (semi[i] - smin) / (smax - smin) - 1.0f; /* -1..1 */
        pos *= PL_ATOMIC_LOAD_RLX(&eng->spread);
        pl_voice_pool_set_pan_position(eng->pool, idx[i], pos);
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

    eng->sampleRate = 48000.0;
    eng->nChannels = 1;
    eng->prepared = 0;
    /* Nur Fallback fuer den nicht initialisierten Zustand: der Produktivpfad
     * setzt FFT/Oversampling ueber pl_poly_engine_set_fft_size() aus den
     * Parametern (WP-26/S5b); PL_POLY_FFT_SIZE/OSAMP sind kein fester Wert. */
    eng->fftSize = PL_POLY_FFT_SIZE;
    eng->osamp = PL_POLY_OSAMP;
    PL_ATOMIC_STORE_RLX(&eng->mixMode, PL_MIX_SUM_1_OVER_N);
    PL_ATOMIC_STORE_RLX(&eng->dryWet, 1.0f);
    PL_ATOMIC_STORE_RLX(&eng->spread, 0.0f);
    PL_ATOMIC_STORE_RLX(&eng->refMode, PL_POLY_REF_FOLLOW_INPUT);
    eng->a4 = 440.0f;
    eng->fixedReferenceNote = 69;   /* A4 */
    eng->detF0 = 0.0f;
    eng->detVoiced = 0;
    eng->heldDetF0 = 0.0f;
    eng->heldDetValid = 0;
    eng->detOctPend = 0;
    eng->unvoicedRun = 0;
    eng->attackSnap = 0;
    eng->glideMs = 80.0f;
    eng->phaseLock = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT;
    eng->formantMode = SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    eng->formantShift = 1.0;
    eng->formantMix   = 1.0;
    eng->lpcOrder     = PL_LPC_ORDER;
    PL_ATOMIC_STORE_RLX(&eng->pitchOffsetSemis, 0.0f);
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

    /* AGC-Koeffizient (300 ms). */
    eng->agcCoef = (float)(1.0 - exp(-1.0 / (0.300 * eng->sampleRate)));

    /* Dry/Wet-Mischung (Dry-Ring, Wet-Gate, Limiter) auf die TATSAECHLICHE
       Wet-Gruppenlaufzeit (= gemeldete Latenz der konfigurierten FFT) auslegen.
       Die Latenz kommt ausschliesslich aus pl_latency_samples(); Allokation
       findet nur hier (Message-Thread) statt. */
    if (eng->mix != NULL)
        pl_mix_prepare(eng->mix, eng->sampleRate, nChannels, maxBlock,
                       poly_latency(eng));
    if (eng->mix != NULL)
        pl_mix_set_dry_wet(eng->mix, PL_ATOMIC_LOAD_RLX(&eng->dryWet));

    /* Engines vorallokieren (Nicht-Audio-Thread). Konfiguration vor dem
       Aufbau an den Pool weiterreichen. */
    pl_voice_pool_set_engine_config(eng->pool, eng->fftSize, eng->osamp);
    pl_voice_pool_set_motor(eng->pool, eng->motor);
    pl_voice_pool_set_psync_window_ms(eng->pool, eng->psyncWindowMs);
    pl_voice_pool_prepare(eng->pool, eng->sampleRate, nChannels);
    pl_voice_pool_set_spread(eng->pool, PL_ATOMIC_LOAD_RLX(&eng->spread));
    pl_voice_pool_set_glide_ms(eng->pool, eng->glideMs);
    /* WP-45: frisch gebaute Stimmen-Engines erben den Phase-Lock-Modus. */
    pl_voice_pool_set_phase_lock_mode(eng->pool, eng->phaseLock);
    /* WP-60: Formant-Betriebsart ebenfalls vererben. */
    pl_voice_pool_set_formant_mode(eng->pool, eng->formantMode);
    /* WP-62: Formant-Shift-Ratio ebenfalls vererben. */
    pl_voice_pool_set_formant_shift(eng->pool, eng->formantShift);
    /* WP-70a: Praegestaerke ebenfalls vererben. */
    pl_voice_pool_set_formant_mix(eng->pool, eng->formantMix);
    /* WP-62-Rest: LPC-Ordnung ebenfalls vererben. */
    pl_voice_pool_set_lpc_order(eng->pool, eng->lpcOrder);

    pl_poly_engine_reset(eng);
    eng->prepared = 1;
}

void pl_poly_engine_reset(PL_PolyEngine* eng)
{
    if (eng == NULL)
        return;
    pl_voice_pool_reset(eng->pool);
    memset(eng->inFIFO, 0, sizeof(eng->inFIFO));
    memset(eng->voiceFrame, 0, sizeof(eng->voiceFrame));
    eng->fifoIdx = 0;
    /* Der Detection-Zustand (f0/voiced) bleibt ueber einen Reset erhalten:
       Reset ist ein Audio-Neustart, kein neuer Analyse-Bezug. */
    eng->agcGain = 1.0f;
    eng->inRmsSlow = 0.0f;
    eng->wetRmsSlow = 0.0f;
    /* PL_Mix: Ring/Gate/Limiter zuruecksetzen; die Wet-Glaettung springt dabei
       auf das aktuelle dryWet-Ziel (kein Start-Glide). */
    if (eng->mix != NULL)
        pl_mix_reset(eng->mix);
    eng->lastWetRms = 0.0f;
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

void pl_poly_engine_set_detected_f0(PL_PolyEngine* eng, float f0, int voiced)
{
    if (eng == NULL)
        return;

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
        return;
    }

    /* Voiced: laufende Pause ist beendet. */
    eng->unvoicedRun = 0;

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
     * Faktoren sofort (Snap), nicht ueber die Glide. */
    if (!eng->detVoiced)
        eng->attackSnap = 1;

    eng->heldDetF0 = f0;
    eng->heldDetValid = 1;
    eng->detOctPend = 0;
    eng->detF0 = f0;
    eng->detVoiced = 1;
}

void pl_poly_engine_set_glide_ms(PL_PolyEngine* eng, float ms)
{
    if (eng == NULL)
        return;
    eng->glideMs = ms;
    pl_voice_pool_set_glide_ms(eng->pool, ms);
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

void pl_poly_engine_set_motor(PL_PolyEngine* eng, int motor)
{
    if (eng == NULL)
        return;
    if (motor < PL_VOICE_MOTOR_VOCODER || motor > PL_VOICE_MOTOR_PSYNC)
        motor = PL_VOICE_MOTOR_VOCODER;
    eng->motor = motor;
}

int pl_poly_engine_get_motor(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->motor : PL_VOICE_MOTOR_VOCODER;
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
    (void)velocity;
    if (eng == NULL || eng->pool == NULL)
        return -1;
    /* Stimmen-Index zurueckgeben (fuer den Noten-Spiegel im Swap-Layer). */
    return pl_voice_pool_note_on(eng->pool, note, note_factor(eng, note));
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
     * pitchSemitones/Bend-Offset, der in note_factor() eingeht). */
    for (v = 0; v < nV; v++) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        if (vo == NULL)
            continue;
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING)
            pl_voice_pool_snap_voice_factor(eng->pool, v,
                                            voice_target_factor(eng, vo));
        else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0)
            vo->pendingFactor = voice_target_factor_note(eng, vo,
                                                         vo->pendingNote);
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
    int gateWish;

    if (eng == NULL || eng->pool == NULL || eng->mix == NULL || !eng->prepared)
        return;

    if (nCh < 1) nCh = 1;
    if (nCh > PL_MAX_CHANNELS) nCh = PL_MAX_CHANNELS;
    /* Wirksame Stimmenzahl (WP-46 Schritt 2): min(maxVoices, Obergrenze).
     * Im neutralen Default exakt maxVoices -> unveraendertes Verhalten. */
    nV = pl_voice_pool_get_effective_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES) nV = PL_MAX_VOICES;

    /* Gate-Wunsch einmal pro Block lesen (atomar, kein Lock). */
    gateWish = PL_ATOMIC_LOAD_RLX(&eng->gateOverride);

    /* Zaehler pro Block (allokationsfrei, atomar): genau nV Entscheidungen
     * "verarbeitet" vs. "uebersprungen (reine IDLE-Stimme ohne Note)". Bei
     * Stille ohne Noten ergibt das voicesProcessed == 0 und
     * voicesSkippedIdle == nV pro Block. voicePrimeBlocks zaehlt Bloecke, in
     * denen mindestens eine Stimme primte. */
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

    /* Faktoren der klingenden Noten nachziehen (Tracking). Ohne gueltige
     * Detection wird der Faktor GEHALTEN (kein Neuberechnen aus A4/Clamp).
     * Im Fixed-Modus (detektionsunabhaengig) immer aktualisieren. */
    {
        const int detOk = eng->detVoiced
            || (PL_ATOMIC_LOAD_RLX(&eng->refMode) == PL_POLY_REF_FIXED_A4);
        for (v = 0; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            if (vo == NULL)
                continue;
            if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING
                || vo->state == PL_VOICE_PRIMING) {
                const float tgt = voice_target_factor(eng, vo);
                if (eng->attackSnap) {
                    /* Attack (unvoiced -> voiced): Faktor SOFORT setzen (Snap),
                       damit die Glide nicht von unten hochfaehrt. */
                    pl_voice_pool_snap_voice_factor(eng->pool, v, tgt);
                } else if (vo->factorOverrideValid || detOk) {
                    /* Ein gueltiger externer Override wird unabhaengig von der
                     * Detection nachgezogen (REFERENCE haelt selbst den letzten
                     * Wert); ohne Override gilt unveraendert die alte Bedingung
                     * detOk -> bit-identisches Neutralverhalten. */
                    pl_voice_pool_set_voice_factor(eng->pool, v, tgt);
                }
            } else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0) {
                vo->pendingFactor = voice_target_factor_note(eng, vo,
                                                             vo->pendingNote);
            }
        }
        if (eng->attackSnap)
            eng->attackSnap = 0;
    }

    /* Pan-Positionen pro Block nach Tonhoehe neu verteilen (der Pool glaettet
       sie sampleweise ~100 ms, damit bestehende Stimmen nicht springen). */
    refresh_pans(eng, nV);

    for (s = 0; s < nSamples; s++) {
        float wet[PL_MAX_CHANNELS];
        float raw[PL_MAX_CHANNELS];
        unsigned inValid = 0u;
        float inSq = 0.0f, wetSq = 0.0f;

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

        /* Input aus dem Snapshot in den gemeinsamen FIFO laden. */
        for (ch = 0; ch < nCh; ch++) {
            if (inValid & (1u << ch))
                eng->inFIFO[ch][eng->fifoIdx] = raw[ch];
        }

        /* Envelope aller Stimmen um ein Sample fortschreiten. */
        pl_voice_pool_tick(eng->pool);

        /* Rohsumme aller klingenden Noten (inkl. Dekorrelation + Pan).
           Es gibt keine Carrier-Stimme mehr; jede Stimme ist eine Note. */
        for (ch = 0; ch < nCh; ch++)
            wet[ch] = 0.0f;

        for (v = 0; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            if (vo == NULL)
                continue;
            /* Reine IDLE-Stimmen werden vollstaendig uebersprungen: kein
               Allpass-Update, kein Gain, keine Pan-Aktualisierung. */
            if (!pl_voice_pool_voice_needs_process(eng->pool, v))
                continue;
            for (ch = 0; ch < nCh; ch++)
                wet[ch] += pl_voice_pool_voice_sample(eng->pool, v, ch,
                                                      vo->outFIFO[ch][eng->fifoIdx]);
        }

        /* Gain-Normalisierung (Modus-abhaengig, mit stetigem gsum).
           BEWUSSTE FOLGE der Carrier-Entfernung: gsum zaehlt nur noch die
           klingenden Noten. Eine einzelne Note wird dadurch ~6 dB lauter als
           frueher (der /2 durch den stets aktiven Carrier entfaellt). Das ist
           gewollt und wird NICHT per Threshold/Makeup kaschiert. */
        {
            float gsum = pl_voice_pool_gain_sum(eng->pool);
            float norm;

            for (ch = 0; ch < nCh; ch++) {
                if (inValid & (1u << ch))
                    inSq += raw[ch] * raw[ch];
            }
            if (nCh > 0) inSq /= (float)nCh;
            for (ch = 0; ch < nCh; ch++)
                wetSq += wet[ch] * wet[ch];
            if (nCh > 0) wetSq /= (float)nCh;

            if (PL_ATOMIC_LOAD_RLX(&eng->mixMode) == PL_MIX_SUM_1_OVER_N) {
                norm = 1.0f / gsum;
            } else if (PL_ATOMIC_LOAD_RLX(&eng->mixMode) == PL_MIX_SUM_1_OVER_SQRT_N) {
                norm = 1.0f / sqrtf(gsum);
            } else {
                /* AUTO_AGC: langsamer Pegelabgleich auf die Eingangs-RMS. */
                float rIn, rWet, tgt, lo;
                eng->inRmsSlow += eng->agcCoef * (inSq - eng->inRmsSlow);
                eng->wetRmsSlow += eng->agcCoef * (wetSq - eng->wetRmsSlow);
                rIn = sqrtf(eng->inRmsSlow + 1e-12f);
                rWet = sqrtf(eng->wetRmsSlow + 1e-12f);
                tgt = rIn / rWet;
                lo = 1.0f / (4.0f * (float)nV);
                if (tgt < lo) tgt = lo;
                if (tgt > 2.0f) tgt = 2.0f;         /* max. +6 dB */
                eng->agcGain += eng->agcCoef * (tgt - eng->agcGain);
                norm = eng->agcGain;
            }

            for (ch = 0; ch < nCh; ch++)
                wet[ch] *= norm;
        }

        /* Dry/Wet-Mischung, Wet-Gate und Limiter ueber PL_Mix (WP-26/S5b).
           Dry-Quelle ist der ROHWERT-Snapshot von input_1 (nicht der Ausgang),
           das Gate haengt ausschliesslich vom Notenzustand ab (offen, solange
           eine Stimme klingt bzw. gehalten wird). Dry wird nie gemutet; es
           kommt latenzausgeglichen 1:1 auf beiden Kanaelen durch. */
        {
            float dryMono = (inValid & 1u) ? raw[0] : 0.0f;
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

            pl_mix_push(eng->mix, dryMono);   /* Dry VOR der Ausgabe */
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
        if (eng->fifoIdx >= PL_POLY_FRAME_SIZE) {
            eng->fifoIdx = 0;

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
                /* WP-75 (Diagnose): Die gemeinsame Analyse laeuft bei
                 * "bewahren" auch im Vocoder-Motor. Dort wirkt sie nicht auf
                 * den Klang (der Vocoder nutzt die Cepstrum-Huelle), liefert
                 * aber die k-Werte fuer die Analyzer-Anzeige. */
                if (lpcShared != NULL && (modePreserve || modeRemove)) {
                    int anyNeed = 0;
                    int vv;
                    for (vv = 0; vv < nV; vv++) {
                        PL_Voice* vv_vo = pl_voice_pool_get_voice(eng->pool, vv);
                        if (vv_vo == NULL)
                            continue;
                        if (!pl_voice_pool_voice_needs_process(eng->pool, vv))
                            continue;
                        if (modePreserve || vv_vo->formantWarm != 0
                            || vv_vo->formantBlend < 1.0f) {
                            anyNeed = 1;
                            break;
                        }
                    }
                    if (anyNeed) {
                        const float* sin[PL_MAX_CHANNELS];
                        int sc;
                        for (sc = 0; sc < eng->nChannels; ++sc)
                            sin[sc] = eng->inFIFO[sc];
                        pl_lpc_shared_process(lpcShared,
                                              (const float* const*)sin,
                                              eng->nChannels,
                                              PL_POLY_FRAME_SIZE);
                    }
                }
            }

            /* Alle vorallokierten Stimmen erhalten denselben Frame ->
               sample-genaue Synchronitaet und identische Latenz. */
            for (v = 0; v < nV; v++) {
                PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
                if (vo == NULL || vo->engine == NULL)
                    continue;
                /* Reine IDLE-Stimmen rechnen KEINEN FFT-Frame (Hauptlast-
                   Reduktion). Primende Stimmen rechnen weiter (sie primen
                   sich ueber ein Frame pro Hop selbst vor). */
                if (!pl_voice_pool_voice_needs_process(eng->pool, v))
                    continue;

                if (eng->motor == PL_VOICE_MOTOR_PSOLA && vo->psola != NULL) {
                    const float* pin[PL_MAX_CHANNELS];
                    float* pout[PL_MAX_CHANNELS];
                    float period = 0.0f;
                    int ch;
                    /* Fix (WP-48): Umschaltblende je Sample dieses Frames. Sie
                     * dient ZUGLEICH der Eingabe-Morphose (Residuum <-> Roh)
                     * und der Ausgabe-Ueberblendung (Direktpfad <-> LPC-Ausgang).
                     * Beide Quellen liegen so mit derselben PSOLA-Latenz an
                     * (kein Kammfilter). Reiner Stack-Scratch, keine Allokation. */
                    float bramp[PL_POLY_FRAME_SIZE];

                    if (eng->detVoiced && eng->detF0 > 0.0f)
                        period = (float)(eng->sampleRate / (double)eng->detF0);

                    if (vo->lpc != NULL && vo->psolaLpc != NULL) {
                        const float* lpcIn[PL_MAX_CHANNELS];
                        float* resid[PL_MAX_CHANNELS];
                        const float* resPin[PL_MAX_CHANNELS];
                        float* resPout[PL_MAX_CHANNELS];
                        const float* synIn[PL_MAX_CHANNELS];
                        float* synOut[PL_MAX_CHANNELS];
                        /* Quelle der Blende: bei PRESERVE das Forward-Ergebnis
                         * (lpcResid), bei REMOVE das Motor-Signal P(e) (lpcOut). */
                        const float* blendSrc[PL_MAX_CHANNELS];
                        int lpcReady, anyLess, wantPreserve, modePreserve, lpcRun, j;
                        int warmDone = 0;   /* Vorlauf endet in DIESEM Frame */
                        int needLpc, modeRemove, modeActive;
                        float btgt, bstep, b, gain, dirRms;

                        /* 1. Direktpfad IMMER rechnen (auf dem ROHsignal).
                         * Er bleibt dadurch fuer das Zurueckschalten warm und
                         * liefert im reinen Direktpfad bit-identisch das
                         * bisherige Ergebnis P(x). */
                        for (ch = 0; ch < eng->nChannels; ++ch) {
                            pin[ch]  = eng->inFIFO[ch];
                            pout[ch] = eng->voiceFrame[ch];
                        }
                        pl_psola_voice_set_period(vo->psola, period);
                        pl_psola_voice_set_factor(vo->psola, vo->factor);
                        pl_psola_voice_process(vo->psola, pin, pout,
                                               eng->nChannels,
                                               PL_POLY_FRAME_SIZE);

                        /* 2. Analyse NUR bei Bedarf (Fix 2, WP-72): Die LPC-
                         * Kette (Autokorrelation + Levinson) wird ausschliesslich
                         * gebraucht, wenn der Formant-Modus PRESERVE ist - und
                         * zwar ab dem ERSTEN PRESERVE-Frame, damit beim Blenden-
                         * beginn ein gefuelltes Analysefenster und geglaettete
                         * Koeffizienten vorliegen. Waehrend Vorlauf, Blende und
                         * Rueckblende (formantWarm != 0 bzw. formantBlend < 1)
                         * laeuft sie ebenfalls. Bei "Formant aus" und in den
                         * anderen Motoren bleibt sie aus: dann wird auch kein
                         * Residuum gebraucht (lpcRun == 0). Das spart die
                         * Analyse komplett (vormals ~23 % eines Kerns). */
                        modePreserve = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(
                            eng->formantMode);
                        /* WP-75: "entfernen" nutzt denselben Whitening-Pfad,
                         * laesst aber das Forward-Filter weg (Ausgabe = P(e)). */
                        modeRemove = (eng->formantMode
                                      == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
                        modeActive = modePreserve || modeRemove;
                        needLpc = modeActive
                                  || (vo->formantWarm != 0)
                                  || (vo->formantBlend < 1.0f);
                        lpcReady = 0;
                        if (needLpc) {
                            for (ch = 0; ch < eng->nChannels; ++ch) {
                                lpcIn[ch] = eng->inFIFO[ch];
                                resid[ch] = vo->lpcResid[ch];
                            }
                            pl_lpc_set_factor((PL_Lpc*)vo->lpc, (double)vo->factor);
                            pl_lpc_set_tracking_f0(
                                (PL_Lpc*)vo->lpc,
                                (eng->detVoiced && eng->detF0 > 0.0f)
                                    ? (double)eng->detF0 * (double)vo->factor
                                    : 0.0);
                            pl_lpc_analyze((PL_Lpc*)vo->lpc, lpcIn, resid,
                                           eng->nChannels, PL_POLY_FRAME_SIZE);
                            lpcReady = pl_lpc_window_full((PL_Lpc*)vo->lpc);
                        }
                        wantPreserve = modeActive && lpcReady;

                        /* 3. Zustandsmaschine LPC-Pfad:
                         * formantWarm  0 = ruht, > 0 = Vorlauf laeuft,
                         * < 0 = Vorlauf fertig (einblenden). Beim Wechsel AUF
                         * Preserve bekommt die eigene LPC-PSOLA (und das
                         * Forward-Filter) einen Vorlauf bei Ausgabe-Gewicht 0,
                         * damit ihre Latenz/Kaltstart-Transiente nicht hoerbar
                         * eingeblendet wird. Kein Dauerbetrieb (siehe unten). */
                        /* Fix 2 (WP-72): Der Vorlauf startet schon beim PRESERVE-
                         * WUNSCH (modePreserve), nicht erst bei gefuelltem
                         * Analysefenster. Dadurch laeuft die Analyse waehrend der
                         * gesamten 200 ms an und fuellt ihr Fenster (2048 Samples
                         * = 42,7 ms) sowie die Glaettung (50 ms) rechtzeitig vor
                         * dem Blendenbeginn auf. Die Blende selbst setzt weiterhin
                         * erst bei wantPreserve (Fenster voll) ein. */
                        if (!modeActive) {
                            if (vo->formantBlend >= 1.0f)
                                vo->formantWarm = 0;
                        } else if (vo->formantWarm == 0
                                   && vo->formantBlend >= 1.0f) {
                            vo->formantWarm = (int)(PL_POLY_FORMANT_WARM_MS
                                                    * 0.001 * eng->sampleRate);
                            /* Fix (WP-72): Pegel-Einmessung neu beginnen. */
                            vo->warmInRms = 0.0f;
                            vo->warmPathRms = 0.0f;
                        }
                        if (vo->formantWarm > 0) {
                            btgt = 1.0f;             /* noch Direktpfad */
                            vo->formantWarm -= PL_POLY_FRAME_SIZE;
                            if (vo->formantWarm <= 0) {
                                vo->formantWarm = -1; /* Vorlauf fertig */
                                /* WP-75: Der Frame, in dem der Vorlauf endet,
                                 * ist der letzte mit gemessenem Pfadpegel. Die
                                 * Pegel-Vorbelegung muss HIER passieren - nach
                                 * dem Dekrement ist formantWarm bereits -1, die
                                 * fruehere Bedingung "formantWarm > 0" griff
                                 * deshalb nie, rmsIn blieb 0 und der Regler zog
                                 * den Pfad auf Faktor 1 (Loch von ~17 dB). */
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

                        /* 5. LPC-Seite.
                         * Die eigene PSOLA auf dem Residuum laeuft ab dem
                         * ersten PRESERVE-Frame (auch schon vor vollem
                         * Analysefenster), damit ihr Korn-Anker deterministisch
                         * am Signalstart sitzt - sonst ist der Anker versetzt
                         * und es entsteht dauerhaft mehr Interharmonischen-
                         * Muell. In reiner IGNORE-Ruhe bleibt sie aus (kein
                         * Dauerbetrieb der Formantkette). Der allererste Lauf
                         * ist frisch (create-Reset); bei Wieder-Aktivierung nach
                         * IGNORE wird sie zurueckgesetzt (keine veralteten
                         * Puffer). Das Forward-Filter rechnet nur, wenn sein
                         * Ausgang gebraucht wird (Blende aktiv oder Vorlauf). */
                        lpcRun = anyLess || (vo->formantWarm > 0) || modeActive;
                        if (lpcRun && !vo->lpcWasRun && vo->lpcHasRun) {
                            pl_psola_voice_reset(vo->psolaLpc);
                            pl_psola_voice_set_factor(vo->psolaLpc, vo->factor);
                        }
                        vo->lpcWasRun = lpcRun;
                        if (lpcRun) {
                            vo->lpcHasRun = 1;
                            for (ch = 0; ch < eng->nChannels; ++ch) {
                                resPin[ch]  = vo->lpcResid[ch];  /* e   */
                                resPout[ch] = vo->lpcOut[ch];    /* P(e) */
                            }
                            pl_psola_voice_set_period(vo->psolaLpc, period);
                            pl_psola_voice_set_factor(vo->psolaLpc, vo->factor);
                            pl_psola_voice_process(vo->psolaLpc, resPin, resPout,
                                                   eng->nChannels,
                                                   PL_POLY_FRAME_SIZE);
                            if (anyLess || vo->formantWarm > 0 || warmDone) {
                                /* WP-75: Der Regler laeuft auch WAEHREND der
                                 * Blende. Er regelt den unskalierten Pfadpegel
                                 * gegen den Direktpegel (nicht gegen den
                                 * Ausgang), eine Rueckkopplung mit der Blende
                                 * gibt es deshalb nicht. Vorher wurde er hier
                                 * angehalten; mit den schmaleren Polen (kein
                                 * Lag-Window) springt der Pfadpegel beim
                                 * Blendenbeginn, der Regler zog anschliessend
                                 * ueber ~500 ms nach -> Loch von 17 dB. */
                                pl_lpc_set_level_hold((PL_Lpc*)vo->lpc, 0);
                                if (modePreserve) {
                                    for (ch = 0; ch < eng->nChannels; ++ch) {
                                        synIn[ch]  = vo->lpcOut[ch];
                                        synOut[ch] = vo->lpcResid[ch];
                                    }
                                    pl_lpc_synthesize((PL_Lpc*)vo->lpc, synIn,
                                                      synOut, eng->nChannels,
                                                      PL_POLY_FRAME_SIZE);
                                    for (ch = 0; ch < eng->nChannels; ++ch)
                                        blendSrc[ch] = vo->lpcResid[ch];
                                } else {
                                    /* "entfernen": P(e) ohne Forward-Filter. */
                                    for (ch = 0; ch < eng->nChannels; ++ch)
                                        blendSrc[ch] = vo->lpcOut[ch];
                                }
                                /* Pegel mit dem im Vorlauf gemessenen Verhaeltnis
                                 * anheben, damit "entfernen" nicht leise wird. */
                                gain = 1.0f;
                                dirRms = 0.0f;
                                if (modeRemove) {
                                    /* Startwert aus der Vorlauf-Messung. Die
                                     * Feinregelung laeuft NACH der Blende auf
                                     * dem Ausgang (impulshaftes Residuum laesst
                                     * sich aus dem Frame-RMS schlecht schaetzen). */
                                    if (vo->removeGain <= 0.0f
                                        && vo->warmPathRms > 1.0e-9f)
                                        vo->removeGain = vo->warmInRms
                                                         / vo->warmPathRms;
                                    dirRms = (float)poly_frame_rms(
                                        eng->voiceFrame[0], PL_POLY_FRAME_SIZE);
                                    gain = vo->removeGain;
                                    if (gain < 1.0f) gain = 1.0f;
                                    /* Whitening nimmt rund 40 dB heraus; der
                                     * Ausgleich braucht daher bis ~+60 dB. */
                                    if (gain > 1024.0f) gain = 1024.0f;
                                }
                                /* Fix (WP-72): Pegel-Nachfuehrung waehrend des
                                 * Vorlaufs auf den laufenden Direktpfad
                                 * einmessen. Einzel-Frame-RMS schwankt mit dem
                                 * Korn-Raster, deshalb laeuft eine 30-ms-EMA;
                                 * am Ende des Vorlaufs wird EINMAL vorbelegt.
                                 * Damit startet die Blende pegelgleich, obwohl
                                 * die LPC-Kette erst mit PRESERVE kalt
                                 * anlaeuft (Fix 2); der Vorlauf bleibt 200 ms. */
                                if (lpcReady
                                    && (vo->formantWarm > 0 || warmDone)) {
                                    const float dRms = (float)poly_frame_rms(
                                        eng->voiceFrame[0], PL_POLY_FRAME_SIZE);
                                    const float pRms = (float)poly_frame_rms(
                                        blendSrc[0], PL_POLY_FRAME_SIZE);
                                    if (vo->warmInRms <= 0.0f) {
                                        vo->warmInRms = dRms;
                                        vo->warmPathRms = pRms;
                                    } else {
                                        vo->warmInRms += 0.16f
                                            * (dRms - vo->warmInRms);
                                        vo->warmPathRms += 0.16f
                                            * (pRms - vo->warmPathRms);
                                    }
                                    /* WP-75: KEINE Pegel-Vorbelegung mehr. Der
                                     * laufende Regler im Forward-Filter pflegt
                                     * rmsIn (aus pl_lpc_analyze) und rmsOut (aus
                                     * dem Pfadausgang) und ist nach 200 ms
                                     * Vorlauf eingeschwungen. Ein einmaliges
                                     * Setzen aus der 30-ms-EMA warf ihn um bis
                                     * zu 24 dB zurueck - genau das Loch am
                                     * Blendenbeginn. */
                                    (void)vo->warmInRms;
                                    (void)vo->warmPathRms;
                                }
                                /* Ausgabe ueberblenden: b=1 Direkt, b=0 LPC. */
                                for (ch = 0; ch < eng->nChannels; ++ch) {
                                    for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                                        const float bj = bramp[j];
                                        eng->voiceFrame[ch][j] =
                                            bj * eng->voiceFrame[ch][j]
                                            + (1.0f - bj) * gain
                                              * blendSrc[ch][j];
                                    }
                                }
                                /* WP-75: Feinregelung des "entfernen"-Pegels
                                 * auf dem Ausgang. Das Whitening-Residuum ist
                                 * impulshaft; der Frame-RMS unterschaetzt es,
                                 * deshalb wird langsam auf den Direktpegel
                                 * nachgezogen (max. +-10 % je Frame). */
                                if (modeRemove && dirRms > 1.0e-9f) {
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
                    } else {
                        for (ch = 0; ch < eng->nChannels; ++ch) {
                            pin[ch]  = eng->inFIFO[ch];
                            pout[ch] = eng->voiceFrame[ch];
                        }
                        pl_psola_voice_set_period(vo->psola, period);
                        pl_psola_voice_set_factor(vo->psola, vo->factor);
                        pl_psola_voice_process(vo->psola, pin, pout,
                                               eng->nChannels,
                                               PL_POLY_FRAME_SIZE);
                    }
                } else if (eng->motor == PL_VOICE_MOTOR_PSYNC
                           && vo->psync != NULL) {
                    /* Dritter Motor: pitch-synchrone FFT. Periode aus dem
                     * vorhandenen Detektor; unvoiced -> 0 (Engine faellt auf
                     * ein sicheres Standardfenster zurueck). */
                    const float* pin[PL_MAX_CHANNELS];
                    float* pout[PL_MAX_CHANNELS];
                    float period = 0.0f;
                    int ch;
                    if (eng->detVoiced && eng->detF0 > 0.0f)
                        period = (float)(eng->sampleRate / (double)eng->detF0);

                    /* 1. Direktpfad IMMER: P(x) auf dem Rohsignal. Er bleibt
                     * warm und liefert im reinen Direktpfad bit-identisch das
                     * bisherige Ergebnis. */
                    for (ch = 0; ch < eng->nChannels; ++ch) {
                        pin[ch]  = eng->inFIFO[ch];
                        pout[ch] = eng->voiceFrame[ch];
                    }
                    pl_psync_set_period((PL_Psync*)vo->psync, period);
                    pl_psync_set_factor((PL_Psync*)vo->psync, vo->factor);
                    pl_psync_process((PL_Psync*)vo->psync, pin, pout,
                                     eng->nChannels, PL_POLY_FRAME_SIZE);

                    /* 2. Formantpfad (WP-71): Whitening -> zweite FFT (P(e)) ->
                     * Forward-Filter, Ausgabe mit derselben 20-ms-Blende und
                     * demselben 200-ms-Vorlauf wie PSOLA. Nur wenn die
                     * LPC-Kette und der zweite Pfad existieren. */
                    if (vo->lpc != NULL && vo->psyncLpc != NULL) {
                        const float* lpcIn[PL_MAX_CHANNELS];
                        float* resid[PL_MAX_CHANNELS];
                        const float* resPin[PL_MAX_CHANNELS];
                        float* resPout[PL_MAX_CHANNELS];
                        const float* synIn[PL_MAX_CHANNELS];
                        float* synOut[PL_MAX_CHANNELS];
                        const float* blendSrc[PL_MAX_CHANNELS];
                        int lpcReady, anyLess, wantPreserve, modePreserve, lpcRun, j;
                        int warmDone = 0;   /* Vorlauf endet in DIESEM Frame */
                        int needLpc, modeRemove, modeActive;
                        float btgt, bstep, b, gain, dirRms;
                        float bramp[PL_POLY_FRAME_SIZE];

                        /* 2a. Whitening VOR der FFT, nur bei Bedarf (Fix 2,
                         * WP-72): Die Analyse laeuft genau dann, wenn der
                         * Formant-Modus PRESERVE ist - ab dem ERSTEN PRESERVE-
                         * Frame, damit beim Blendenbeginn Analysefenster und
                         * geglaettete Koeffizienten bereitstehen - sowie waehrend
                         * Vorlauf/Blende/Rueckblende (formantWarm != 0 bzw.
                         * formantBlend < 1). Bei "Formant aus" und anderen
                         * Motoren bleibt sie aus; das Residuum wird dort nicht
                         * gebraucht (lpcRun == 0). */
                        modePreserve = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(
                            eng->formantMode);
                        modeRemove = (eng->formantMode
                                      == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
                        modeActive = modePreserve || modeRemove;
                        needLpc = modeActive
                                  || (vo->formantWarm != 0)
                                  || (vo->formantBlend < 1.0f);
                        lpcReady = 0;
                        if (needLpc) {
                            for (ch = 0; ch < eng->nChannels; ++ch) {
                                lpcIn[ch] = eng->inFIFO[ch];
                                resid[ch] = vo->lpcResid[ch];
                            }
                            pl_lpc_set_factor((PL_Lpc*)vo->lpc, (double)vo->factor);
                            pl_lpc_set_tracking_f0(
                                (PL_Lpc*)vo->lpc,
                                (eng->detVoiced && eng->detF0 > 0.0f)
                                    ? (double)eng->detF0 * (double)vo->factor
                                    : 0.0);
                            pl_lpc_analyze((PL_Lpc*)vo->lpc, lpcIn, resid,
                                           eng->nChannels, PL_POLY_FRAME_SIZE);
                            lpcReady = pl_lpc_window_full((PL_Lpc*)vo->lpc);
                        }
                        wantPreserve = modeActive && lpcReady;

                        /* 2b. Zustandsmaschine Vorlauf -> Blende (1 = Direkt). */
                        /* Fix 2 (WP-72): Vorlauf startet beim PRESERVE-WUNSCH,
                         * die Blende erst bei vollem Analysefenster. */
                        if (!modeActive) {
                            if (vo->formantBlend >= 1.0f)
                                vo->formantWarm = 0;
                        } else if (vo->formantWarm == 0
                                   && vo->formantBlend >= 1.0f) {
                            vo->formantWarm = (int)(PL_POLY_FORMANT_WARM_MS
                                                    * 0.001 * eng->sampleRate);
                            /* Fix (WP-72): Pegel-Einmessung neu beginnen. */
                            vo->warmInRms = 0.0f;
                            vo->warmPathRms = 0.0f;
                        }
                        if (vo->formantWarm > 0) {
                            btgt = 1.0f;             /* noch Direktpfad */
                            vo->formantWarm -= PL_POLY_FRAME_SIZE;
                            if (vo->formantWarm <= 0) {
                                vo->formantWarm = -1; /* Vorlauf fertig */
                                /* WP-75: siehe erster Zweig - Vorbelegung im
                                 * letzten Vorlauf-Frame markieren. */
                                warmDone = 1;
                            }
                        } else if (vo->formantWarm < 0) {
                            btgt = wantPreserve ? 0.0f : 1.0f; /* einblenden */
                        } else {
                            btgt = 1.0f;             /* ruht: Direktpfad */
                        }

                        /* Blende je Sample (0 = LPC, 1 = Direktpfad). */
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

                        /* 2c. LPC-Pfad. Er laeuft ab dem ersten PRESERVE-Frame
                         * (deterministischer Anker) bzw. rund um den Wechsel. */
                        lpcRun = anyLess || (vo->formantWarm > 0) || modeActive;
                        if (lpcRun && !vo->lpcWasRun && vo->lpcHasRun) {
                            /* nach Pause: zweite FFT frisch; Koeffizienten der
                             * gemeinsamen LPC-Instanz bleiben warm. */
                            pl_psync_reset((PL_Psync*)vo->psyncLpc);
                        }
                        vo->lpcWasRun = lpcRun;
                        if (lpcRun) {
                            vo->lpcHasRun = 1;
                            /* Residuum durch die zweite FFT (Verschiebung);
                             * Ausgang landet in lpcOut. */
                            for (ch = 0; ch < eng->nChannels; ++ch) {
                                resPin[ch]  = vo->lpcResid[ch];  /* e   */
                                resPout[ch] = vo->lpcOut[ch];    /* P(e) */
                            }
                            pl_psync_set_period((PL_Psync*)vo->psyncLpc, period);
                            pl_psync_set_factor((PL_Psync*)vo->psyncLpc, vo->factor);
                            pl_psync_process((PL_Psync*)vo->psyncLpc,
                                             resPin, resPout,
                                             eng->nChannels, PL_POLY_FRAME_SIZE);
                            if (anyLess || vo->formantWarm > 0 || warmDone) {
                                /* WP-75: Regler laeuft auch in der Blende
                                 * (siehe PSOLA-Zweig). */
                                pl_lpc_set_level_hold((PL_Lpc*)vo->lpc, 0);
                                if (modePreserve) {
                                    /* Forward-Filter (P(e) -> Audio mit Formanten). */
                                    for (ch = 0; ch < eng->nChannels; ++ch) {
                                        synIn[ch]  = vo->lpcOut[ch];
                                        synOut[ch] = vo->lpcResid[ch];
                                    }
                                    pl_lpc_synthesize((PL_Lpc*)vo->lpc, synIn,
                                                      synOut, eng->nChannels,
                                                      PL_POLY_FRAME_SIZE);
                                    for (ch = 0; ch < eng->nChannels; ++ch)
                                        blendSrc[ch] = vo->lpcResid[ch];
                                } else {
                                    /* "entfernen": P(e) aus lpcOut. */
                                    for (ch = 0; ch < eng->nChannels; ++ch)
                                        blendSrc[ch] = vo->lpcOut[ch];
                                }
                                gain = 1.0f;
                                dirRms = 0.0f;
                                if (modeRemove) {
                                    /* Startwert aus der Vorlauf-Messung; Fein-
                                     * regelung nach der Blende (siehe PSOLA). */
                                    if (vo->removeGain <= 0.0f
                                        && vo->warmPathRms > 1.0e-9f)
                                        vo->removeGain = vo->warmInRms
                                                         / vo->warmPathRms;
                                    dirRms = (float)poly_frame_rms(
                                        eng->voiceFrame[0], PL_POLY_FRAME_SIZE);
                                    gain = vo->removeGain;
                                    if (gain < 1.0f) gain = 1.0f;
                                    if (gain > 1024.0f) gain = 1024.0f;
                                }
                                /* Fix (WP-72): Pegel-Einmessung wie im PSOLA-
                                 * Pfad (siehe oben): EMA waehrend des Vorlaufs,
                                 * einmalige Vorbelegung an dessen Ende. */
                                if (lpcReady
                                    && (vo->formantWarm > 0 || warmDone)) {
                                    const float dRms = (float)poly_frame_rms(
                                        eng->voiceFrame[0], PL_POLY_FRAME_SIZE);
                                    const float pRms = (float)poly_frame_rms(
                                        blendSrc[0], PL_POLY_FRAME_SIZE);
                                    if (vo->warmInRms <= 0.0f) {
                                        vo->warmInRms = dRms;
                                        vo->warmPathRms = pRms;
                                    } else {
                                        vo->warmInRms += 0.16f
                                            * (dRms - vo->warmInRms);
                                        vo->warmPathRms += 0.16f
                                            * (pRms - vo->warmPathRms);
                                    }
                                    /* WP-75: keine Vorbelegung (siehe PSOLA-Zweig). */
                                    (void)vo->warmInRms;
                                    (void)vo->warmPathRms;
                                }
                                for (ch = 0; ch < eng->nChannels; ++ch) {
                                    for (j = 0; j < PL_POLY_FRAME_SIZE; ++j) {
                                        const float bj = bramp[j];
                                        eng->voiceFrame[ch][j] =
                                            bj * eng->voiceFrame[ch][j]
                                            + (1.0f - bj) * gain
                                              * blendSrc[ch][j];
                                    }
                                }
                                /* WP-75: Feinregelung des "entfernen"-Pegels
                                 * auf dem Ausgang (siehe PSOLA-Zweig oben). */
                                if (modeRemove && dirRms > 1.0e-9f) {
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
                    }
                } else {
                    sparta_pitchShift_apply(vo->engine, vo->factor,
                                            PL_POLY_FRAME_SIZE,
                                            (float*)eng->inFIFO,
                                            (float*)eng->voiceFrame);
                }

                memcpy(vo->outFIFO, eng->voiceFrame, sizeof(vo->outFIFO));
                /* Engine lief seit dem letzten Reset -> Spaetere Reaktivierung
                 * dieser Stimme braucht Priming (veraltete Puffer). */
                vo->ranSinceReset = 1;
                PL_ATOMIC_ADD_RLX(&eng->ctrFrames, 1ull);
            }
        }
    }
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
