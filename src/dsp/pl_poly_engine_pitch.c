/*
 * PitchLab - Poly-Engine: pitch snap/pull, note-to-factor, vibrato & panning
 * (WP-121 Stage 2 split from monolithic pl_poly_engine.c).
 */

#include "pl_poly_engine_internal.h"


void pl_pe_reset_vibrato_lfo(PL_PolyEngine* eng)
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
void pl_pe_update_pitch_snap_state(PL_PolyEngine* eng, int nSamples)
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

float pl_pe_note_factor(const PL_PolyEngine* eng, int note)
{
    return note_factor_ex(eng, note, 0.0f);
}

float pl_pe_voice_vib_semis(const PL_PolyEngine* eng, int v,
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
 * bit-identisch zu pl_pe_note_factor(). */
float pl_pe_voice_target_factor_note_v(const PL_PolyEngine* eng, int v,
                                        const PL_Voice* vo, int note,
                                        int* vibActiveOut)
{
    float vibSemis = pl_pe_voice_vib_semis(eng, v, vo, vibActiveOut);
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
    /* WP-87b: per-voice MPE/CLAP tuning is part of the modulation path so it
     * bypasses Glide lag and updates at frame rate. Zero = exact bypass. */
    if (vo != NULL && vo->exprTuneCur != 0.0f && isfinite(vo->exprTuneCur)) {
        vibSemis += vo->exprTuneCur;
        if (vibActiveOut != NULL) *vibActiveOut = 1;
    }
    if (vo != NULL && vo->factorOverrideValid)
        return poly_apply_offset_and_clamp_ex(eng, (double)vo->factorOverride,
                                              vibSemis);
    return note_factor_ex(eng, note, vibSemis);
}

float pl_pe_voice_target_factor_v(const PL_PolyEngine* eng, int v,
                                   const PL_Voice* vo, int* vibActiveOut)
{
    return pl_pe_voice_target_factor_note_v(eng, v, vo,
                                      (vo != NULL) ? vo->note : -1,
                                      vibActiveOut);
}

/* Unmoduliertes Basis-Faktor-Ziel einer Stimme (ohne Vibrato, ohne
 * Humanizer). Dient als Glide-Ziel, damit Glide strikt VOR Humanizer und
 * Vibrato laeuft (keine Daempfung von Pitch Drift / Onset Scoop). */
float pl_pe_voice_base_target_factor_v(const PL_PolyEngine* eng,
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
float pl_pe_note_factor_float_ex(const PL_PolyEngine* eng, double midi,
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
    float mod = pl_pe_voice_vib_semis(eng, v, vo, vibActiveOut);
    mod += pl_humanize_voice_semis(eng->humanize, v);
    if (vo != NULL && vo->exprTuneCur != 0.0f && isfinite(vo->exprTuneCur)) {
        mod += vo->exprTuneCur;
        if (vibActiveOut != NULL) *vibActiveOut = 1;
    }
    return mod;
}

/* Aktueller Basis-Faktor einer Stimme (Glide-Lage oder FREE-Gleitwert) mit
 * Modulation. Reine Berechnung, veraendert keinen Zustand. */
float pl_pe_voice_effective_factor_now(const PL_PolyEngine* eng, int v,
                                             const PL_Voice* vo)
{
    int vibActive = 0;
    const float modSemis = poly_voice_mod_semis(eng, v, vo, &vibActive);

    if (vo->glideCurMidi >= 0.0f)
        return pl_pe_note_factor_float_ex(eng, (double)vo->glideCurMidi, modSemis);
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
int pl_pe_is_det_midi_voice(const PL_PolyEngine* eng,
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
void pl_pe_update_frame_factors(PL_PolyEngine* eng, int nV)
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

        /* WP-87b: advance the 5 ms per-voice tuning smoother once per frame. */
        if (vo->exprTuneCur != vo->exprTuneTarget) {
            const float coef = pl_voice_pool_get_expr_tune_coef(eng->pool);
            if (coef >= 1.0f) {
                vo->exprTuneCur = vo->exprTuneTarget;
            } else {
                vo->exprTuneCur += coef * (vo->exprTuneTarget - vo->exprTuneCur);
                if (fabsf(vo->exprTuneTarget - vo->exprTuneCur) < 1.0e-4f)
                    vo->exprTuneCur = vo->exprTuneTarget;
            }
        }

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
                eff = pl_pe_note_factor_float_ex(eng, (double)vo->glideCurMidi,
                                           modSemis);
                /* WP-99b: glideCurFactor bleibt IMMER unmoduliert. Nur so
                 * kann spaeter (Snap-Ende, Atempause) keine veraltete
                 * Modulation mehrfach aufaddiert werden. */
                vo->glideCurFactor = pl_pe_note_factor_float_ex(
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
void pl_pe_refresh_pans(PL_PolyEngine* eng, int nV)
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

