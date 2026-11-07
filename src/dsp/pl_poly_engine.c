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

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* Limiter-Schwelle -0.3 dBFS (linear). */
#define PL_LIMIT_DB        ( -0.3f )
#define PL_SQRT2           ( 1.41421356f )

/* Oktav-/Ausreisser-Schutz der Detection (identisch zum FactorResolver). */
#define PL_POLY_OCTAVE_JUMP_SEMIS   ( 11.0f )
#define PL_POLY_JUMP_CONFIRM_FRAMES ( 3 )

struct PL_PolyEngine {
    PL_VoicePool* pool;
    double sampleRate;
    int    nChannels;
    int    prepared;

    /* Engine-Konfiguration (FFT/Oversampling) der Stimmen. Default 4096/4;
     * im Produktionsbetrieb fest, fuer Tests/Re-Init konfigurierbar. */
    int    fftSize;
    int    osamp;

    /* gemeinsamer Input-FIFO/Hop */
    float  inFIFO[PL_MAX_CHANNELS][PL_POLY_FRAME_SIZE];
    int    fifoIdx;
    float  voiceFrame[PL_MAX_CHANNELS][PL_POLY_FRAME_SIZE]; /* Scratch pro Voice */

    /* Parameter */
    int    mixMode;
    float  dryWet;          /* 0..1 (1 = 100% wet) */
    float  spread;
    int    refMode;
    float  a4;
    int    fixedReferenceNote; /* Fixed-Modus: Referenz-Note (Default 69) */
    float  detF0;
    int    detVoiced;
    float  heldDetF0;          /* zuletzt akzeptierte plausible f0 */
    int    heldDetValid;
    int    detOctPend;         /* Bestaetigungszaehler Oktavsprung */
    int    attackSnap;         /* 1 = naechster Block: Faktor sofort setzen */
    float  glideMs;
    float  pitchOffsetSemis; /* globaler Halbton-Offset (Carrier + Harmonien) */
    float  carrierGain;      /* linearer Pegel der Stimme 0 (carrierLevel) */

    /* Auto-AGC (300 ms) */
    float  agcGain;
    float  inRmsSlow;
    float  wetRmsSlow;
    float  agcCoef;

    /* Peak-Limiter (instant attack, ~50 ms release) */
    float  limThresh;
    float  limGain[PL_MAX_CHANNELS];
    float  limRelCoef;

    /* Dry-Verzoegerung (auf Plugin-Latenz ausgerichtet) */
    float* dryBuf[PL_MAX_CHANNELS];
    int    dryLen;
    int    dryPos;

    /* Diagnose */
    float  lastWetRms;
};

/* ------------------------------------------------------------------------- */
/*                                Helfer                                     */
/* ------------------------------------------------------------------------- */

/* KORREKTE GRUPPENLAUFZEIT des Wet-Pfads = FRAME + FFT (osamp-unabhaengig).
 *
 * Herleitung: Der 128er-Poly-FIFO/Hop gibt einen Block erst aus, nachdem er
 * ihn gesammelt und an sparta_pitchShift_apply() uebergeben hat -> +FRAME_SIZE.
 * Die Engine selbst hat die Netto-Laufzeit inFifoLatency + stepSize = FFT
 * (volle Fensterlaenge; per Impulsantwort verifiziert). Summe = FRAME + FFT.
 * Fuer Default 128 + 4096 = 4224.
 *
 * Hinweis: Die Poly-Engine laeuft mit FESTER FFT (PL_POLY_FFT_SIZE=4096); der
 * fftSize-Parameter wirkt hier nicht. Der fruehere Meldewert 3200 unterschlug
 * stepSize (= FFT/osamp) und war um 1024 zu klein (siehe
 * tests/latency_matrix_test.c, L1). */
static int poly_latency(const PL_PolyEngine* eng)
{
    int fft = (eng != NULL && eng->fftSize > 0) ? eng->fftSize : PL_POLY_FFT_SIZE;
    return PL_POLY_FRAME_SIZE + fft;
}

/* Fuer die Dry-Ring-Dimensionierung identisch zur gemeldeten Latenz: eine
 * phasenrichtige Dry/Wet-Mischung erfordert, dass der Dry-Pfad exakt die
 * tatsaechliche Wet-Gruppenlaufzeit verzoegert (kein Kammfilter). */
static int poly_actual_latency(const PL_PolyEngine* eng)
{
    return poly_latency(eng);
}

/* Note -> Pitch-Faktor gemaess pitchReference (Spezifikation G.2). */
static float note_factor(const PL_PolyEngine* eng, int note)
{
    double f = 1.0;

    if (note < 0)
        return 1.0f;

    switch (eng->refMode) {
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
             * Die Audio-Referenz laeuft ueber den eigenen Modus REFERENCE
             * (Mono-Codec-Pfad); MIDI_POLY kennt keinen per-Stimme-
             * Audioreferenzpfad. */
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

    /* Globaler Halbton-Offset (pitchSemitones): addiert sich zu jeder Note. */
    if (isfinite(eng->pitchOffsetSemis) && eng->pitchOffsetSemis != 0.0f)
        f *= exp2((double)eng->pitchOffsetSemis / 12.0);

    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < SPARTA_PITCH_SHIFT_MIN_FACTOR)
        f = SPARTA_PITCH_SHIFT_MIN_FACTOR;
    if (f > SPARTA_PITCH_SHIFT_MAX_FACTOR)
        f = SPARTA_PITCH_SHIFT_MAX_FACTOR;
    return (float)f;
}

/* Carrier-Faktor (Stimme 0) aus dem globalen Offset. */
static float offset_factor(const PL_PolyEngine* eng)
{
    double f = 1.0;
    if (eng != NULL && isfinite(eng->pitchOffsetSemis))
        f = exp2((double)eng->pitchOffsetSemis / 12.0);
    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < SPARTA_PITCH_SHIFT_MIN_FACTOR)
        f = SPARTA_PITCH_SHIFT_MIN_FACTOR;
    if (f > SPARTA_PITCH_SHIFT_MAX_FACTOR)
        f = SPARTA_PITCH_SHIFT_MAX_FACTOR;
    return (float)f;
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
 *  - Carrier ist keine Ausnahme (er zaehlt anhand seines Faktors mit).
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

        if (v == 0)
            sounding = (eng->carrierGain > 1e-6f);      /* stummer Carrier zaehlt nicht */
        else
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
        pos *= eng->spread;
        pl_voice_pool_set_pan_position(eng->pool, idx[i], pos);
    }
}

/* ------------------------------------------------------------------------- */
/*                              Lifecycle                                    */
/* ------------------------------------------------------------------------- */

PL_PolyEngine* pl_poly_engine_create(void)
{
    PL_PolyEngine* eng = (PL_PolyEngine*)calloc(1, sizeof(PL_PolyEngine));
    int ch;

    if (eng == NULL)
        return NULL;

    eng->pool = pl_voice_pool_create();
    if (eng->pool == NULL) {
        free(eng);
        return NULL;
    }

    eng->sampleRate = 48000.0;
    eng->nChannels = 1;
    eng->prepared = 0;
    eng->fftSize = PL_POLY_FFT_SIZE;
    eng->osamp = PL_POLY_OSAMP;
    eng->mixMode = PL_MIX_SUM_1_OVER_N;
    eng->dryWet = 1.0f;
    eng->spread = 0.0f;
    eng->refMode = PL_POLY_REF_FOLLOW_INPUT;
    eng->a4 = 440.0f;
    eng->fixedReferenceNote = 69;   /* A4 */
    eng->detF0 = 0.0f;
    eng->detVoiced = 0;
    eng->heldDetF0 = 0.0f;
    eng->heldDetValid = 0;
    eng->detOctPend = 0;
    eng->attackSnap = 0;
    eng->glideMs = 80.0f;
    eng->pitchOffsetSemis = 0.0f;
    eng->carrierGain = 1.0f;   /* 0 dB */
    eng->agcGain = 1.0f;
    eng->limThresh = powf(10.0f, PL_LIMIT_DB / 20.0f);
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
        eng->limGain[ch] = 1.0f;
    return eng;
}

void pl_poly_engine_destroy(PL_PolyEngine** eng)
{
    int ch;
    if (eng == NULL || *eng == NULL)
        return;
    if ((*eng)->pool != NULL)
        pl_voice_pool_destroy(&(*eng)->pool);
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        if ((*eng)->dryBuf[ch] != NULL)
            free((*eng)->dryBuf[ch]);
    }
    free(*eng);
    *eng = NULL;
}

void pl_poly_engine_prepare(PL_PolyEngine* eng, double sampleRate,
                            int nChannels, int maxBlock)
{
    int ch;
    (void)maxBlock;

    if (eng == NULL)
        return;

    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_MAX_CHANNELS) nChannels = PL_MAX_CHANNELS;
    eng->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    eng->nChannels = nChannels;

    /* Dry-Verzoegerung auf die TATSAECHLICHE Wet-Gruppenlaufzeit (= gemeldete
       Latenz) auslegen, damit Dry und Wet bei Mischverhaeltnissen phasenrichtig
       stehen (kein Kammfilter). Der Ring wird hier (Message-Thread)
       vorallokiert bzw. bei Latenzaenderung neu dimensioniert. */
    eng->dryLen = poly_actual_latency(eng);
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        if (eng->dryBuf[ch] != NULL)
            free(eng->dryBuf[ch]);
        eng->dryBuf[ch] = (float*)calloc((size_t)eng->dryLen, sizeof(float));
    }

    /* AGC- und Limiter-Koeffizienten */
    eng->agcCoef = (float)(1.0 - exp(-1.0 / (0.300 * eng->sampleRate)));
    eng->limRelCoef = (float)(1.0 - exp(-1.0 / (0.050 * eng->sampleRate)));

    /* Engines vorallokieren (Nicht-Audio-Thread). Konfiguration vor dem
       Aufbau an den Pool weiterreichen. */
    pl_voice_pool_set_engine_config(eng->pool, eng->fftSize, eng->osamp);
    pl_voice_pool_prepare(eng->pool, eng->sampleRate, nChannels);
    pl_voice_pool_set_spread(eng->pool, eng->spread);
    pl_voice_pool_set_glide_ms(eng->pool, eng->glideMs);

    pl_poly_engine_reset(eng);
    eng->prepared = 1;
}

void pl_poly_engine_reset(PL_PolyEngine* eng)
{
    int ch;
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
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
        eng->limGain[ch] = 1.0f;
    eng->dryPos = 0;
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        if (eng->dryBuf[ch] != NULL)
            memset(eng->dryBuf[ch], 0, (size_t)eng->dryLen * sizeof(float));
    }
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
    eng->mixMode = mode;
}

void pl_poly_engine_set_dry_wet(PL_PolyEngine* eng, float wet01)
{
    if (eng == NULL)
        return;
    if (wet01 < 0.0f) wet01 = 0.0f;
    if (wet01 > 1.0f) wet01 = 1.0f;
    eng->dryWet = wet01;
}

void pl_poly_engine_set_spread(PL_PolyEngine* eng, float spread01)
{
    if (eng == NULL)
        return;
    if (spread01 < 0.0f) spread01 = 0.0f;
    if (spread01 > 1.0f) spread01 = 1.0f;
    eng->spread = spread01;
    pl_voice_pool_set_spread(eng->pool, spread01);
}

void pl_poly_engine_set_reference(PL_PolyEngine* eng, int refMode)
{
    if (eng != NULL)
        eng->refMode = refMode;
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

    /* Unvoiced / ungueltig: letzten Zustand halten (kein Clamp-Faktor). */
    if (!voiced || !isfinite(f0) || f0 <= 0.0f) {
        eng->detVoiced = 0;
        eng->detF0 = 0.0f;
        eng->detOctPend = 0;
        return;
    }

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

void pl_poly_engine_set_pitch_offset_semitones(PL_PolyEngine* eng, float semitones)
{
    if (eng == NULL)
        return;
    if (!isfinite(semitones))
        semitones = 0.0f;
    if (semitones < -24.0f) semitones = -24.0f;
    if (semitones >  24.0f) semitones =  24.0f;
    eng->pitchOffsetSemis = semitones;
}

void pl_poly_engine_set_carrier_level_db(PL_PolyEngine* eng, float db)
{
    if (eng == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < -60.0f) db = -60.0f;
    if (db >  12.0f) db =  12.0f;
    /* -60 dB (bzw. kleiner) = stumm. 0 dB => Faktor 1.0 (unveraendert). */
    eng->carrierGain = (db <= -60.0f) ? 0.0f : powf(10.0f, db / 20.0f);
}

int pl_poly_engine_get_latency(const PL_PolyEngine* eng)
{
    return poly_latency(eng);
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

void pl_poly_engine_snap_factors(PL_PolyEngine* eng)
{
    int nV, v;

    if (eng == NULL || eng->pool == NULL)
        return;

    nV = pl_voice_pool_get_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES) nV = PL_MAX_VOICES;

    /* Carrier (Stimme 0) folgt dem globalen Offset (pitchSemitones + Bend). */
    {
        PL_Voice* carrier = pl_voice_pool_get_voice(eng->pool, 0);
        if (carrier != NULL)
            carrier->factor = offset_factor(eng);
        pl_voice_pool_snap_voice_factor(eng->pool, 0, offset_factor(eng));
    }

    for (v = 1; v < nV; v++) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        if (vo == NULL)
            continue;
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING)
            pl_voice_pool_snap_voice_factor(eng->pool, v, note_factor(eng, vo->note));
        else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0)
            vo->pendingFactor = note_factor(eng, vo->pendingNote);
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

    if (eng == NULL || eng->pool == NULL || !eng->prepared)
        return;

    if (nCh < 1) nCh = 1;
    if (nCh > PL_MAX_CHANNELS) nCh = PL_MAX_CHANNELS;
    nV = pl_voice_pool_get_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES) nV = PL_MAX_VOICES;

    /* Carrier (Stimme 0) folgt dem globalen Halbton-Offset pitchSemitones. */
    {
        PL_Voice* carrier = pl_voice_pool_get_voice(eng->pool, 0);
        if (carrier != NULL)
            carrier->factor = offset_factor(eng);
    }

    /* Faktoren der klingenden Stimmen nachziehen (Tracking). Ohne gueltige
     * Detection wird der Faktor GEHALTEN (kein Neuberechnen aus A4/Clamp).
     * Im Fixed-Modus (detektionsunabhaengig) immer aktualisieren. */
    {
        const int detOk = eng->detVoiced
            || (eng->refMode == PL_POLY_REF_FIXED_A4);
        for (v = 1; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            if (vo == NULL)
                continue;
            if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING) {
                if (eng->attackSnap) {
                    /* Attack (unvoiced -> voiced): Faktor SOFORT setzen (Snap),
                       damit die Glide nicht von unten hochfaehrt. */
                    pl_voice_pool_snap_voice_factor(eng->pool, v,
                                                    note_factor(eng, vo->note));
                } else if (detOk) {
                    pl_voice_pool_set_voice_factor(eng->pool, v,
                                                   note_factor(eng, vo->note));
                }
            } else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0) {
                vo->pendingFactor = note_factor(eng, vo->pendingNote);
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
                raw[ch] = src[s];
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

        /* Rohsumme aller Stimmen (inkl. Dekorrelation + Pan). Der Carrier
           (Stimme 0) wird mit carrierGain skaliert; die Harmonien bleiben
           unberuehrt. carrierLevel wirkt als eigener Stimmpegel, NICHT als
           Teil der 1/N-Normierung. */
        for (ch = 0; ch < nCh; ch++)
            wet[ch] = 0.0f;

        for (v = 0; v < nV; v++) {
            PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
            float vg;
            if (vo == NULL)
                continue;
            vg = (v == 0) ? eng->carrierGain : 1.0f;
            if (vg == 0.0f)
                continue;   /* stummer Carrier: kein Beitrag */
            for (ch = 0; ch < nCh; ch++)
                wet[ch] += vg * pl_voice_pool_voice_sample(eng->pool, v, ch,
                                                           vo->outFIFO[ch][eng->fifoIdx]);
        }

        /* Gain-Normalisierung (Modus-abhaengig, mit stetigem gsum). Die
           1/N-Normierung zaehlt den Carrier als Stimme mit, damit das
           Absenken des Carrier-Levels die Harmonien nicht lauter macht. */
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

            if (eng->mixMode == PL_MIX_SUM_1_OVER_N) {
                norm = 1.0f / gsum;
            } else if (eng->mixMode == PL_MIX_SUM_1_OVER_SQRT_N) {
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

        /* Dry/Wet + Limiter + Ausgabe. */
        for (ch = 0; ch < nCh; ch++) {
            /* Roh-Eingang aus dem Snapshot (VOR jedem Output-Write gesichert). */
            float dryIn = (inValid & (1u << ch)) ? raw[ch] : 0.0f;
            float dry = 0.0f, x, a, gNeed;

            if (eng->dryBuf[ch] != NULL && eng->dryLen > 0)
                dry = eng->dryBuf[ch][eng->dryPos];

            x = dry * (1.0f - eng->dryWet) + wet[ch] * eng->dryWet;

            if (!isfinite(x))
                x = 0.0f;

            a = fabsf(x);
            gNeed = (a > eng->limThresh) ? (eng->limThresh / a) : 1.0f;
            if (gNeed < eng->limGain[ch])
                eng->limGain[ch] = gNeed;                        /* instant attack */
            else
                eng->limGain[ch] += (1.0f - eng->limGain[ch]) * eng->limRelCoef;

            x *= eng->limGain[ch];
            /* Garantierte Grenze: Float-Rundung von gNeed kann minimal ueber
               die Schwelle laufen -> hart begrenzen (|out| <= -0.3 dBFS). */
            if (x >  eng->limThresh) x =  eng->limThresh;
            if (x < -eng->limThresh) x = -eng->limThresh;
            if (!isfinite(x) || fabsf(x) < 1e-30f)
                x = 0.0f;

            if (out[ch] != NULL)
                out[ch][s] = x;

            /* Den ECHTEN Eingang in den Dry-Ring schreiben (NICHT den
               Ausgang!). Bei In-Place-Verarbeitung (in == out) wuerde sonst
               der Ausgang zurueckgeschrieben -> Feedback/Loop bzw. Stille. */
            if (eng->dryBuf[ch] != NULL && eng->dryLen > 0)
                eng->dryBuf[ch][eng->dryPos] = dryIn;
        }
        /* Kanaele ohne Ausgabe im Dry-Ring mit dem Mono-/Eingangssignal
           fortschreiben, damit die Verzoegerung kohaerent bleibt. */
        for (ch = nCh; ch < eng->nChannels && ch < PL_MAX_CHANNELS; ch++) {
            if (eng->dryBuf[ch] != NULL && eng->dryLen > 0 && (inValid & 1u))
                eng->dryBuf[ch][eng->dryPos] = raw[0];
        }

        /* Dry-Ring pro Sample fortschreiten (kohaerente Latenzausrichtung). */
        if (eng->dryLen > 0) {
            eng->dryPos++;
            if (eng->dryPos >= eng->dryLen)
                eng->dryPos = 0;
        }

        /* Wet-RMS fuer UI/Diagnose mitschreiben. */
        eng->lastWetRms += eng->agcCoef * (wetSq - eng->lastWetRms);

        /* FIFO/Hop fortschreiten. */
        eng->fifoIdx++;
        if (eng->fifoIdx >= PL_POLY_FRAME_SIZE) {
            eng->fifoIdx = 0;

            /* Alle vorallokierten Stimmen erhalten denselben Frame ->
               sample-genaue Synchronitaet und identische Latenz. */
            for (v = 0; v < nV; v++) {
                PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
                if (vo == NULL || vo->engine == NULL)
                    continue;

                sparta_pitchShift_apply(vo->engine, vo->factor,
                                        PL_POLY_FRAME_SIZE,
                                        (float*)eng->inFIFO,
                                        (float*)eng->voiceFrame);

                memcpy(vo->outFIFO, eng->voiceFrame, sizeof(vo->outFIFO));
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
