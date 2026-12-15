/*
 * PitchLab - Poly-Swap (Teil A: FFT-/Oversampling-Anbindung der Poly-Engine)
 *
 * Zwei PL_PolyEngine-Instanzen mit atomarem Handle-Tausch und Crossfade.
 * Siehe pl_poly_swap.h fuer das Thread-Modell.
 *
 * Speicher/Threads:
 *  - `prepare`/`reconfigure`/`collect_garbage` laufen im Message-Thread und
 *    duerfen allokieren/freigeben.
 *  - `process` laeuft im Audio-Thread: KEINE Allokation, KEIN Lock.
 *    Der einzige nennenswerte Zusatzaufwand ist das Mitscheiben der
 *    Eingangs-Historie (fuer das Vorwaerts-Priming der neuen Instanz).
 */

#include "pl_poly_swap.h"
#include "pl_beatbox_sep.h"   /* Paket H: Modellanzahl fuer Beatbox-Modus */
#include "pl_mix.h"           /* WP-92: Choir-Tone-Grenzen (dB) */
#include "pl_latency.h"
#include "pl_lpc.h"               /* WP-62-Rest: PL_LPC_ORDER */
#include "pl_multires.h"          /* Paket F.1c: Short-FFT / Split-Hz Defaults */
#include "sparta_pitch_shift.h"   /* WP-45: Phase-Lock-Default */

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>

/* Klasse-2-Atomik (WP-32a): Parameter-Spiegel, die der Control-Thread setzt
 * und die der Build/Apply-Pfad liest; `enabled` zusaetzlich vom Audio-Thread
 * (hist_push). Relaxed genuegt. */
#define PL_POLY_LOAD_RLX(p)       atomic_load_explicit((p), memory_order_relaxed)
#define PL_POLY_STORE_RLX(p, v)   atomic_store_explicit((p), (v), memory_order_relaxed)

/* WP-32b: atomarer `active`-Engine-Zeiger. Audio-Thread veroeffentlicht mit
 * Release, alle Leser (inkl. Control-Thread-Setter) laden mit Acquire. */
#define PL_POLY_ACTIVE_LOAD(s)     atomic_load_explicit(&(s)->active, memory_order_acquire)
#define PL_POLY_ACTIVE_STORE(s, v) atomic_store_explicit(&(s)->active, (v), memory_order_release)

/* Crossfade-Laenge: 15 ms (Vorgabe ~10-20 ms). */
#define PL_SWAP_FADE_MS      ( 15.0f )

/* Historie-Puffer: muss den groessten Priming-Bedarf (FRAME + max. FFT) plus
 * einen kompletten Verarbeitungsblock fassen, damit ein ueber mehrere
 * Callbacks verteiltes Priming ohne Verlust des aeltesten benoetigten Samples
 * moeglich ist. Bei verteiltem Priming laeuft die Historie waehrend des
 * Primings weiter; daher zusaetzlich maxBlock Reserve. */
#define PL_SWAP_HIST_LEN     ( PL_POLY_FRAME_SIZE + 16384 + PL_POLY_FRAME_SIZE )

struct PL_PolySwap {
    double sampleRate;
    int    nChannels;
    int    maxBlock;
    int    prepared;
    _Atomic int enabled;

    /* Konfigurations-Spiegel (Quelle fuer den Aufbau neuer Engines). */
    int    fftSize;         /* zuletzt akzeptierte/gebaute FFT (Message-Thread) */
    int    osamp;           /* zuletzt akzeptiertes/gebautes Oversampling */
    int    targetFft;       /* zuletzt gebaute FFT (Build-Spiegel, intern) */
    int    targetOsamp;     /* zuletzt gebautes Oversampling (Build-Spiegel) */
    _Atomic int    maxVoices;
    _Atomic int    mixMode;
    _Atomic float  dryWet;
    _Atomic float  spread;
    _Atomic int    refMode;
    _Atomic float  a4;
    _Atomic int    fixedReferenceNote;
    _Atomic float  glideMs;
    /* WP-92: Choir Tone (dB) und Portamento-Modus. */
    _Atomic float  choirBassDb;
    _Atomic float  choirAirDb;
    _Atomic int    portamentoMode;
    _Atomic int    phaseLock;   /* WP-45/E.3-Modus: 0=Aus, 1=Phase-Lock, 2=Gebiet */
    _Atomic int    formantMode; /* WP-60: 0=Ignore, 1=Preserve, 2=Remove */
    _Atomic int    formantModel; /* Paket H: 0=Nativ, >=1=NN-Modell     */
    _Atomic double formantShift; /* WP-62: 1.0=Erhalt, 0.0=wandert mit */
    _Atomic double formantMix;   /* WP-70a: Praegestaerke 0..1          */
    _Atomic int    lpcOrder;     /* WP-62-Rest: LPC-Ordnung 4..64       */
    /* WP-82/WP-99c: Voice-Humanizing-Spiegel fuer die aktive Engine und jeden
     * Reconfigure-Build. */
    _Atomic float  humAmount;
    _Atomic float  humTimingMs;
    _Atomic float  humDetuneCents;
    _Atomic float  humScoop;
    _Atomic float  humDynamics;
    _Atomic float  humFormantSpreadPct;
    _Atomic float  humRetriggerMs;
    /* WP-110b: Voice Character laeuft ueber den Humanizer-Spiegel. */
    _Atomic float  humVoiceCharPct;
    _Atomic float  pitchOffsetSemis;
    /* Paket M: MIDI-Expressivitaet (atomare Spiegel fuer aktive & neue Engines) */
    _Atomic float  velocityDepth;
    _Atomic float  modDepthCents;
    _Atomic int    aftertouchMode;
    _Atomic float  modWheel;
    _Atomic float  channelPressure;
    /* WP-114: per-voice ADSR mirror + per-call Dry override. */
    _Atomic float  envAttackMs;
    _Atomic float  envDecayMs;
    _Atomic float  envSustainPct;
    _Atomic float  envReleaseMs;
    _Atomic int    harmonyEnvEnabled;
    const float*   dryOverride;
    int            dryOverrideLen;
    /* WP-46 Schritt 2/3: Gate-Wunsch und wirksame Stimmen-Obergrenze als
     * Spiegel, damit jede neu gebaute Engine sie erbt. */
    _Atomic int    gateOverride;
    _Atomic int    voiceCeiling;
    /* WP-46 Schritt 5: externer Faktor-Override je Stimme (Spiegel fuer die
     * aktive Engine und fuer jeden Reconfigure-Build). Default: ungueltig. */
    _Atomic int    ovrValid[PL_MAX_VOICES];
    _Atomic float  ovrFactor[PL_MAX_VOICES];
    /* WP-81d: Chor-Panning-Spiegel fuer Scale / MIDI Chord. */
    _Atomic int    harmonyPanActive;
    _Atomic float  harmonyPan[PL_MAX_VOICES];
    /* WP-100: Unison-Spiegel und Clone-Kennung je Stimme (nur fuer die
     * Notenwiederherstellung beim Reconfigure-Neuaufbau). */
    _Atomic int    unisonMode;
    _Atomic int    unisonMonoMode;
    _Atomic int    voiceIsClone[PL_MAX_VOICES];
    _Atomic float  detF0;   /* vom Audio-Thread geschrieben, beim Build gelesen */
    _Atomic int    detVoiced;

    /* Audio-Thread besitzt diese Zeiger.
     * WP-32b: `active` ist ein atomarer Zeiger (Release-Store im Audio-Thread,
     * Acquire-Load ueberall), damit die Veroeffentlichung beim Swap kein
     * struktureller data race gegen die Control-Thread-Setter/Diagnose ist.
     * Lebensdauer/GC bleiben unveraendert (fading/priming sind audio-thread-
     * eigen; das Freigeben macht weiterhin collect_garbage). */
    _Atomic(PL_PolyEngine*) active;
    PL_PolyEngine* fading;
    int    fadePos;
    int    fadeLen;
    int    fadeSamples;

    /* Budgetiertes Priming (Audio-Thread): die aus dem pending-Slot entnommene
     * neue Engine wird ueber mehrere Callbacks hinweg mit der juengsten
     * Eingangs-Historie vorgefuellt (hoechstens maxBlock Samples je Callback).
     * Die alte Engine bleibt dabei allein hoerbar; der Fade startet erst bei
     * primeRemaining == 0. */
    PL_PolyEngine* priming;
    int    primeNeed;       /* Gesamtbedarf des laufenden Primings */
    int    primeRemaining;  /* noch zu primerende Samples */
    int    primeFed;        /* bereits geprimte Samples */
    long long primeBaseAbs; /* absolute Historie-Index des ersten Samples */
    int    primingFft;      /* FFT der Engine im Priming (fuer Aktivierung) */
    int    primingOsamp;    /* Oversampling der Engine im Priming */
    int    primingMotor;    /* WP-48b: Motor der Engine im Priming */
    long long histAbs;      /* Anzahl je in die Historie geschriebener Samples */
    int    lastPrimeChunk;  /* diagnostisch: Samples im letzten process()-Call */

    /* Message -> Audio: neue Instanz.  Audio -> Message: ausgemusterte Instanz. */
    _Atomic(PL_PolyEngine*) pending;
    _Atomic(PL_PolyEngine*) retired;
    _Atomic int fadingFlag;

    /* Gemeldete/aktivierte Konfiguration: wird AUSSCHLIESSLICH bei der
     * Aktivierung (Swap im Audio-Thread) fortgeschrieben, nie beim Build.
     * pendingFft/pendingOsamp werden vom Service beim Build gesetzt und beim
     * Aktivieren uebernommen. */
    _Atomic int activeFft;
    _Atomic int activeOsamp;
    _Atomic int pendingFft;
    _Atomic int pendingOsamp;
    /* WP-48b: waehlbarer Motor (0=Vocoder, 1=PSOLA, 2=PSYNC). Der Motorwechsel
     * ist ein Reconfigure-Wunsch; die Latenz folgt der AKTIVEN Engine. */
    _Atomic int activeMotor;
    _Atomic int pendingMotor;
    _Atomic int desiredMotor;
    /* Dritter Motor: Fensterobergrenze (ms). Aenderung ist ebenfalls ein
     * Reconfigure-Wunsch, weil sie FFT-Groesse und Latenz festlegt. */
    _Atomic int psyncWindowMs;
    /* WP-96 Teil A: Detector Sync (Ziel-Latenz-Lookahead). Latenzaenderung,
     * daher Reconfigure-Wunsch. */
    _Atomic float detectorSyncMs;
    /* WP-96b: Modus, Auto-Ziel und Freigabe fuer den aktiven Modus. */
    _Atomic int   detectorSyncMode;
    _Atomic float detectorSyncAutoMs;
    _Atomic int   syncActiveForMode;
    /* WP-96 Teil B: live-atomare Spiegel (kein Rebuild, keine Latenz). */
    _Atomic float wetAttackSwellMs;
    _Atomic int   detectorDriven;
    /* Paket F.1c: Multi-Res Short-FFT-Wahl (Reconfigure bei aktivem
     * Multi-Res-Motor) & Live-Split-Hz (ohne Rebuild). */
    _Atomic int   multiResShortFft;
    _Atomic float multiResSplitHz;
    /* Paket G: Beatbox Bypass (0 = Aus, 1 = An). Aenderung triggert Rebuild. */
    _Atomic int   beatboxBypass;
    _Atomic int   activeBeatboxBypass;
    _Atomic int   pendingBeatboxBypass;
    int           primingBeatboxBypass;
    /* WP-111: optionaler LPC-Lookahead (Latenzaenderung -> Rebuild). */
    _Atomic int   formantLookahead;
    _Atomic int   activeFormantLookahead;

    /* Wunsch-Zustand (thread-sicher) vs. gebauter Zustand (Message-Thread).
     * desiredSeq waechst monoton; pending == (desiredSeq != builtSeq).
     * reconfigure() schreibt ausschliesslich diese Felder; der Service baut,
     * bis Soll == Ist. Der Vergleich ist reine Gleichheit (kein Ueberlauf-
     * Problem), damit "pending" nie dauerhaft haengen bleibt. */
    _Atomic int      desiredFft;
    _Atomic int      desiredOsamp;
    _Atomic unsigned desiredSeq;
    _Atomic unsigned builtSeq;

    /* Test-/Diagnose (nur Message-Thread). */
    int      testFailBuilds;   /* >0: naechste Builds zwangsweise fehlschlagen */
    unsigned buildCount;       /* Anzahl tatsaechlich gestarteter Builds */

    /* Noten-Spiegel (Audio schreibt, Message liest beim Neu-Trigger). */
    _Atomic int voiceNote[PL_MAX_VOICES];
    _Atomic int voiceVelocity[PL_MAX_VOICES];

    /* Puffer (nur Message-Thread allokiert). */
    float* scratchA[PL_MAX_CHANNELS];
    float* scratchB[PL_MAX_CHANNELS];
    float* hist[PL_MAX_CHANNELS];
    int    histPos;
    int    histCount;
};

/* ------------------------------------------------------------------------- */
/*                              Helfer                                       */
/* ------------------------------------------------------------------------- */

static int clamp_fft(int fft)
{
    if (fft < 512)   return 512;
    if (fft > 16384) return 16384;
    return fft;
}

static int clamp_osamp(int os)
{
    if (os < 2)  return 2;
    if (os > 32) return 32;
    return os;
}

/* Alle gespiegelten Parameter auf eine Engine anwenden. */
static void apply_params(PL_PolySwap* s, PL_PolyEngine* e)
{
    if (e == NULL)
        return;
    pl_poly_engine_set_max_voices(e, PL_POLY_LOAD_RLX(&s->maxVoices));
    pl_poly_engine_set_mix_mode(e, PL_POLY_LOAD_RLX(&s->mixMode));
    pl_poly_engine_set_dry_wet(e, PL_POLY_LOAD_RLX(&s->dryWet));
    pl_poly_engine_set_spread(e, PL_POLY_LOAD_RLX(&s->spread));
    pl_poly_engine_set_reference(e, PL_POLY_LOAD_RLX(&s->refMode));
    pl_poly_engine_set_a4(e, PL_POLY_LOAD_RLX(&s->a4));
    pl_poly_engine_set_fixed_reference_note(e, PL_POLY_LOAD_RLX(&s->fixedReferenceNote));
    pl_poly_engine_set_glide_ms(e, PL_POLY_LOAD_RLX(&s->glideMs));
    /* WP-92: Choir Tone und Portamento an jede neu gebaute Engine vererben. */
    pl_poly_engine_set_choir_bass_db(e, PL_POLY_LOAD_RLX(&s->choirBassDb));
    pl_poly_engine_set_choir_air_db(e, PL_POLY_LOAD_RLX(&s->choirAirDb));
    /* WP-96 Teil B: live-atomare Spiegel erben (kein Rebuild). */
    pl_poly_engine_set_wet_attack_swell_ms(
        e, PL_POLY_LOAD_RLX(&s->wetAttackSwellMs));
    pl_poly_engine_set_detector_driven(
        e, PL_POLY_LOAD_RLX(&s->detectorDriven));
    pl_poly_engine_set_portamento_mode(e,
                                       PL_POLY_LOAD_RLX(&s->portamentoMode));
    /* WP-45: frisch gebaute Engine erbt den Phase-Lock-Modus. */
    pl_poly_engine_set_phase_lock_mode(e, PL_POLY_LOAD_RLX(&s->phaseLock));
    /* WP-60: Formant-Betriebsart ebenfalls vererben. */
    pl_poly_engine_set_formant_mode(e, PL_POLY_LOAD_RLX(&s->formantMode));
    /* Paket H: gewaehltes Formant-Modell vererben. */
    pl_poly_engine_set_formant_model(e, PL_POLY_LOAD_RLX(&s->formantModel));
    /* WP-62: Formant-Shift-Ratio ebenfalls vererben. */
    pl_poly_engine_set_formant_shift(e, PL_POLY_LOAD_RLX(&s->formantShift));
    /* WP-70a: Praegestaerke ebenfalls vererben. */
    pl_poly_engine_set_formant_mix(e, PL_POLY_LOAD_RLX(&s->formantMix));
    /* WP-82/WP-99c/WP-110b: Humanizing-Einstellungen vererben. */
    {
        PL_HumanizeParams hp;
        hp.amount      = PL_POLY_LOAD_RLX(&s->humAmount);
        hp.timingMs    = PL_POLY_LOAD_RLX(&s->humTimingMs);
        hp.detuneCents = PL_POLY_LOAD_RLX(&s->humDetuneCents);
        hp.scoop       = PL_POLY_LOAD_RLX(&s->humScoop);
        hp.dynamics    = PL_POLY_LOAD_RLX(&s->humDynamics);
        hp.formantSpreadPct =
            PL_POLY_LOAD_RLX(&s->humFormantSpreadPct);
        hp.retriggerMs = PL_POLY_LOAD_RLX(&s->humRetriggerMs);
        hp.voiceCharacterPct =
            PL_POLY_LOAD_RLX(&s->humVoiceCharPct);
        pl_poly_engine_set_humanize(e, &hp);
    }
    /* WP-62-Rest: LPC-Ordnung ebenfalls vererben. */
    pl_poly_engine_set_lpc_order(e, PL_POLY_LOAD_RLX(&s->lpcOrder));
    pl_poly_engine_set_pitch_offset_semitones(e, PL_POLY_LOAD_RLX(&s->pitchOffsetSemis));
    pl_poly_engine_set_velocity_depth(e, PL_POLY_LOAD_RLX(&s->velocityDepth));
    pl_poly_engine_set_mod_depth_cents(e, PL_POLY_LOAD_RLX(&s->modDepthCents));
    pl_poly_engine_set_aftertouch_mode(e, PL_POLY_LOAD_RLX(&s->aftertouchMode));
    pl_poly_engine_set_mod_wheel(e, PL_POLY_LOAD_RLX(&s->modWheel));
    pl_poly_engine_set_channel_pressure(e, PL_POLY_LOAD_RLX(&s->channelPressure));
    pl_poly_engine_set_env_adsr(e,
        PL_POLY_LOAD_RLX(&s->envAttackMs),
        PL_POLY_LOAD_RLX(&s->envDecayMs),
        PL_POLY_LOAD_RLX(&s->envSustainPct),
        PL_POLY_LOAD_RLX(&s->envReleaseMs));
    pl_poly_engine_set_harmony_env_enabled(
        e, PL_POLY_LOAD_RLX(&s->harmonyEnvEnabled));
    /* WP-46 Schritt 2/3: Gate-Wunsch und Stimmen-Obergrenze vererben. */
    pl_poly_engine_set_gate_override(e, PL_POLY_LOAD_RLX(&s->gateOverride));
    pl_poly_engine_set_voice_ceiling(e, PL_POLY_LOAD_RLX(&s->voiceCeiling));
    /* WP-46 Schritt 5: externe Faktor-Overrides erben (REFERENCE). */
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; v++)
            pl_poly_engine_set_voice_factor_override(e, v,
                PL_POLY_LOAD_RLX(&s->ovrFactor[v]),
                PL_POLY_LOAD_RLX(&s->ovrValid[v]));
    }
    /* WP-81d: Chor-Panning erben (Scale / MIDI Chord). */
    {
        int v;
        float pans[PL_MAX_VOICES];
        for (v = 0; v < PL_MAX_VOICES; ++v)
            pans[v] = PL_POLY_LOAD_RLX(&s->harmonyPan[v]);
        if (PL_POLY_LOAD_RLX(&s->harmonyPanActive) != 0)
            pl_poly_engine_set_harmony_pans(e, PL_MAX_VOICES, pans);
        else
            pl_poly_engine_clear_harmony_pans(e);
    }
    /* WP-100: Unison-Betriebsart an jede neu gebaute Engine vererben. */
    pl_poly_engine_set_unison_mode(e, PL_POLY_LOAD_RLX(&s->unisonMode),
                                   PL_POLY_LOAD_RLX(&s->unisonMonoMode));
    pl_poly_engine_set_detected_f0(e, PL_POLY_LOAD_RLX(&s->detF0),
                                   PL_POLY_LOAD_RLX(&s->detVoiced));
    pl_poly_engine_set_multires_split_hz(e,
        PL_POLY_LOAD_RLX(&s->multiResSplitHz));
}

/* Neue Engine vollstaendig bauen (Message-Thread, Allokation erlaubt).
 * Uebernimmt den Noten-Zustand durch Neu-Trigger in Stimmen-Reihenfolge, damit
 * die Zuordnung Note<->Stimme (und damit das Panning) erhalten bleibt. */
static PL_PolyEngine* build_engine(PL_PolySwap* s, int fft, int osamp,
                                  int motor)
{
    PL_PolyEngine* e;
    int v;

    /* Test-Hook: erzwungener Fehlschlag (Verifikation des Fehlerpfads). */
    if (s->testFailBuilds > 0) {
        s->testFailBuilds--;
        return NULL;
    }

    s->buildCount++;
    e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;

    pl_poly_engine_set_fft_size(e, fft, osamp);
    /* WP-48b: Motor VOR prepare setzen (er bestimmt Voice-Pool, Latenz und
     * Dry/Wet-Ring). */
    pl_poly_engine_set_motor(e, motor);
    /* Dritter Motor: Fensterobergrenze ebenfalls vor prepare. */
    pl_poly_engine_set_psync_window_ms(e,
        atomic_load_explicit(&s->psyncWindowMs, memory_order_relaxed));
    pl_poly_engine_set_multires_short_fft(e,
        atomic_load_explicit(&s->multiResShortFft, memory_order_relaxed));
    pl_poly_engine_set_multires_split_hz(e,
        PL_POLY_LOAD_RLX(&s->multiResSplitHz));
    pl_poly_engine_set_beatbox_bypass(e,
        atomic_load_explicit(&s->beatboxBypass, memory_order_relaxed));
    /* WP-111: Lookahead VOR prepare setzen (Delay-Ring + Latenz). */
    pl_poly_engine_set_formant_lookahead(e,
        atomic_load_explicit(&s->formantLookahead, memory_order_relaxed));
    /* WP-96 Teil A/B: Detector Sync VOR prepare setzen (Betriebsart, Ziel und
     * Modusfreigabe legen den syncRing-Lookahead und die gemeldete Latenz der
     * neuen Engine fest). */
    pl_poly_engine_set_detector_sync_ms(e,
        atomic_load_explicit(&s->detectorSyncMs, memory_order_relaxed));
    pl_poly_engine_set_detector_sync_mode(e,
        atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed));
    pl_poly_engine_set_detector_sync_auto_ms(e,
        atomic_load_explicit(&s->detectorSyncAutoMs, memory_order_relaxed));
    pl_poly_engine_set_sync_active_for_mode(e,
        atomic_load_explicit(&s->syncActiveForMode, memory_order_relaxed));
    pl_poly_engine_prepare(e, s->sampleRate, s->nChannels, s->maxBlock);
    apply_params(s, e);          /* vor dem Noten-Trigger (Faktoren korrekt) */

    {
        int mode = PL_POLY_LOAD_RLX(&s->unisonMode);
        int maxV = PL_POLY_LOAD_RLX(&s->maxVoices);
        if (mode == PL_UNISON_OFF) {
            /* Exakt der Bestandsweg (1x). */
            for (v = 0; v < maxV && v < PL_MAX_VOICES; v++) {
                int note = atomic_load_explicit(&s->voiceNote[v],
                                                memory_order_relaxed);
                int vel  = atomic_load_explicit(&s->voiceVelocity[v],
                                                memory_order_relaxed);
                if (note >= 0)
                    pl_poly_engine_note_on(e, note, vel > 0 ? vel : 100);
            }
        } else {
            /* WP-100: nur Primaernoten deduplizieren; der Reconciler baut die
             * Kopien sofort passend zur Betriebsart auf. */
            uint8_t seen[128];
            memset(seen, 0, sizeof(seen));
            for (v = 0; v < maxV && v < PL_MAX_VOICES; v++) {
                int note = atomic_load_explicit(&s->voiceNote[v],
                                                memory_order_relaxed);
                int vel  = atomic_load_explicit(&s->voiceVelocity[v],
                                                memory_order_relaxed);
                int clone = atomic_load_explicit(&s->voiceIsClone[v],
                                                 memory_order_relaxed);
                if (note < 0 || clone)
                    continue;
                if (seen[note & 127])
                    continue;
                seen[note & 127] = 1;
                pl_poly_engine_note_on(e, note, vel > 0 ? vel : 100);
            }
            pl_poly_engine_reconcile_unison_now(e);
        }
    }
    return e;
}

/* Letztes Eingangssample `back` Schritte vor "jetzt" (0 = juengstes). */
static float hist_get(const PL_PolySwap* s, int ch, int back)
{
    int idx;
    if (back < 0 || back >= s->histCount || s->hist[ch] == NULL)
        return 0.0f;
    idx = s->histPos - 1 - back;
    while (idx < 0)
        idx += PL_SWAP_HIST_LEN;
    return s->hist[ch][idx];
}

/* Roh-Eingang in den Historie-Ring schreiben (VOR einem In-Place-Write). */
static void hist_push(PL_PolySwap* s, const float* const* in, int nCh, int n)
{
    int i, ch;
    if (!PL_POLY_LOAD_RLX(&s->enabled) || s->hist[0] == NULL)
        return;
    for (i = 0; i < n; i++) {
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
            const float* src = (ch < nCh && in[ch] != NULL) ? in[ch]
                              : (in[0] != NULL ? in[0] : NULL);
            s->hist[ch][s->histPos] = (src != NULL) ? src[i] : 0.0f;
        }
        s->histPos++;
        if (s->histPos >= PL_SWAP_HIST_LEN)
            s->histPos = 0;
        if (s->histCount < PL_SWAP_HIST_LEN)
            s->histCount++;
        s->histAbs++;
    }
}

/* Sample mit absolutem Historie-Index `absIdx` (0 = erstes je gepushtes
 * Sample). Liefert 0.0f, wenn der Index nicht (mehr) in der Historie liegt. */
static float hist_get_abs(const PL_PolySwap* s, int ch, long long absIdx)
{
    long long back = (s->histAbs - 1) - absIdx;
    if (back < 0 || back >= (long long)s->histCount)
        return 0.0f;
    return hist_get(s, ch, (int)back);
}

/* Priming-Bedarf fuer eine Engine mit FFT `fft`.
 *
 * Fachlich notwendig ist genau die Gruppenlaufzeit der neuen Engine
 * (FRAME + fft): Nach dem Einspeisen dieser Anzahl Samples liefert die Engine
 * ab dem naechsten Sample ein gueltiges Ausgangssample (die Impulsantwort
 * onsetet bei FRAME+fft, siehe Q1/Latenzmatrix). Das frueher zusaetzlich
 * geprimte zweite FRAME war nicht erforderlich; der Fade startet erst nach
 * vollstaendigem Priming. A/B-Null, Latenzmatrix und Offline-Goldens sind
 * davon nicht beruehrt (sie nutzen pl_poly_swap nicht). */
static int prime_need_for_fft(int fft)
{
    if (fft < 0) fft = 0;
    return PL_POLY_FRAME_SIZE + fft;
}

/* Startet das budgetierte Priming fuer die aus `pending` entnommene Engine.
 * Der erste zu primerende Historie-Index wird EINMAL festgehalten; waehrend
 * des Primings weiterlaufende Historie staende sonst nicht mehr zur Verfuegung. */
static void begin_priming(PL_PolySwap* s, PL_PolyEngine* engine,
                          int fft, int osamp, int motor)
{
    /* WP-48b: Der Priming-Bedarf ist die Latenz der NEUEN Engine. Beim Vocoder
     * ist das FRAME + FFT, bei PSOLA der Synthese-Offset. */
    int need = pl_poly_engine_get_latency(engine);
    if (need <= 0)
        need = prime_need_for_fft(fft);
    if (need > s->histCount)
        need = s->histCount;            /* nicht mehr verfuegbar -> kuerzen */
    if (need < 0)
        need = 0;

    s->priming        = engine;
    s->primingFft     = fft;
    s->primingOsamp   = osamp;
    s->primingMotor   = motor;
    s->primingBeatboxBypass = pl_poly_engine_get_beatbox_bypass(engine);
    s->primeNeed      = need;
    s->primeFed       = 0;
    s->primeRemaining = need;
    s->primeBaseAbs   = s->histAbs - need;
    s->lastPrimeChunk = 0;
}

/* Ein Priming-Haeppchen (Muss im Audio-Thread laufen, keine Allokation).
 * Fuehrt hoechstens `budget` (= maxBlock) Samples chronologisch in die neue
 * Engine ein; die Ausgabe wird verworfen. Die alte Engine bleibt aktiv. */
static void prime_step(PL_PolySwap* s, int budget)
{
    int n, k, ch;

    if (s->priming == NULL || s->primeRemaining <= 0)
        return;

    n = s->primeRemaining;
    if (n > budget)
        n = budget;
    if (n > s->maxBlock)               /* Scratch-Groesse nicht ueberschreiten */
        n = s->maxBlock;
    if (n <= 0)
        return;

    for (k = 0; k < n; k++) {
        long long absIdx = s->primeBaseAbs + s->primeFed + k;
        for (ch = 0; ch < s->nChannels; ch++)
            s->scratchB[ch][k] = hist_get_abs(s, ch, absIdx);
    }
    {
        const float* inPtr[PL_MAX_CHANNELS];
        float* outPtr[PL_MAX_CHANNELS];
        for (ch = 0; ch < s->nChannels; ch++) {
            inPtr[ch]  = s->scratchB[ch];
            outPtr[ch] = s->scratchA[ch];   /* Ausgabe verwerfen */
        }
        pl_poly_engine_process(s->priming, inPtr, outPtr, s->nChannels, n);
    }

    s->primeFed       += n;
    s->primeRemaining -= n;
    s->lastPrimeChunk  = n;
}

/* ------------------------------------------------------------------------- */
/*                              Lifecycle                                   */
/* ------------------------------------------------------------------------- */

PL_PolySwap* pl_poly_swap_create(void)
{
    PL_PolySwap* s = (PL_PolySwap*)calloc(1, sizeof(PL_PolySwap));
    int v;

    if (s == NULL)
        return NULL;

    s->sampleRate    = 48000.0;
    s->nChannels     = 1;
    s->maxBlock      = PL_POLY_FRAME_SIZE;
    s->fftSize       = PL_POLY_FFT_SIZE;
    s->osamp         = PL_POLY_OSAMP;
    s->targetFft     = PL_POLY_FFT_SIZE;
    s->targetOsamp   = PL_POLY_OSAMP;
    PL_POLY_STORE_RLX(&s->maxVoices, 4);
    PL_POLY_STORE_RLX(&s->mixMode, PL_MIX_SUM_1_OVER_N);
    PL_POLY_STORE_RLX(&s->dryWet, 1.0f);
    PL_POLY_STORE_RLX(&s->spread, 0.35f);
    PL_POLY_STORE_RLX(&s->refMode, PL_POLY_REF_FOLLOW_INPUT);
    PL_POLY_STORE_RLX(&s->a4, 440.0f);
    PL_POLY_STORE_RLX(&s->fixedReferenceNote, 69);
    PL_POLY_STORE_RLX(&s->glideMs, 80.0f);
    PL_POLY_STORE_RLX(&s->phaseLock, SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT);
    PL_POLY_STORE_RLX(&s->formantMode, SPARTA_PITCH_SHIFT_FORMANT_DEFAULT);
    PL_POLY_STORE_RLX(&s->formantModel, 0);
    PL_POLY_STORE_RLX(&s->formantShift, 1.0);
    PL_POLY_STORE_RLX(&s->formantMix, 1.0);
    PL_POLY_STORE_RLX(&s->lpcOrder, PL_LPC_ORDER);
    /* WP-82/WP-99c/WP-110b: Defaults aus dem Deskriptor (amount = 0 ->
     * bit-identisch, Retrigger 0 ms = Off, Voice Character 0 %). */
    PL_POLY_STORE_RLX(&s->humAmount, 0.0f);
    PL_POLY_STORE_RLX(&s->humTimingMs, 12.0f);
    PL_POLY_STORE_RLX(&s->humDetuneCents, 10.0f);
    PL_POLY_STORE_RLX(&s->humScoop, 0.35f);
    PL_POLY_STORE_RLX(&s->humDynamics, 0.30f);
    PL_POLY_STORE_RLX(&s->humFormantSpreadPct, 0.0f);
    PL_POLY_STORE_RLX(&s->humRetriggerMs, 0.0f);
    PL_POLY_STORE_RLX(&s->humVoiceCharPct, 0.0f);
    PL_POLY_STORE_RLX(&s->pitchOffsetSemis, 0.0f);
    PL_POLY_STORE_RLX(&s->velocityDepth, 0.0f);
    PL_POLY_STORE_RLX(&s->modDepthCents, 50.0f);
    PL_POLY_STORE_RLX(&s->aftertouchMode, PL_AFTERTOUCH_OFF);
    PL_POLY_STORE_RLX(&s->modWheel, 0.0f);
    PL_POLY_STORE_RLX(&s->channelPressure, 0.0f);
    PL_POLY_STORE_RLX(&s->envAttackMs, 0.0f);
    PL_POLY_STORE_RLX(&s->envDecayMs, 0.0f);
    PL_POLY_STORE_RLX(&s->envSustainPct, 100.0f);
    PL_POLY_STORE_RLX(&s->envReleaseMs, 20.0f);
    PL_POLY_STORE_RLX(&s->harmonyEnvEnabled, 0);
    s->dryOverride = NULL;
    s->dryOverrideLen = 0;
    PL_POLY_STORE_RLX(&s->gateOverride, PL_POLY_GATE_NEUTRAL);
    PL_POLY_STORE_RLX(&s->voiceCeiling, 0);
    PL_POLY_STORE_RLX(&s->detF0, 0.0f);
    PL_POLY_STORE_RLX(&s->detVoiced, 0);

    atomic_init(&s->active, NULL);
    atomic_init(&s->pending, NULL);
    atomic_init(&s->retired, NULL);
    atomic_init(&s->fadingFlag, 0);
    atomic_init(&s->desiredFft, s->targetFft);
    atomic_init(&s->desiredOsamp, s->targetOsamp);
    atomic_init(&s->desiredMotor, PL_VOICE_MOTOR_VOCODER);
    atomic_init(&s->activeMotor, PL_VOICE_MOTOR_VOCODER);
    atomic_init(&s->pendingMotor, PL_VOICE_MOTOR_VOCODER);
    atomic_init(&s->psyncWindowMs, 40);
    atomic_init(&s->detectorSyncMs, 0.0f);
    atomic_init(&s->detectorSyncMode, PL_POLY_SYNC_OFF);
    atomic_init(&s->detectorSyncAutoMs, 0.0f);
    /* Direkt genutzte Swaps (Tests) sind freigegeben; PL_Instance setzt den
     * Wert aus (Pitch Mode, Pitch Reference) explizit. */
    atomic_init(&s->syncActiveForMode, 1);
    atomic_init(&s->wetAttackSwellMs, 0.0f);
    atomic_init(&s->detectorDriven, 0);
    atomic_init(&s->multiResShortFft, PL_MULTIRES_SHORT_AUTO);
    atomic_init(&s->multiResSplitHz, PL_MULTIRES_DEFAULT_SPLIT_HZ);
    atomic_init(&s->beatboxBypass, 0);
    atomic_init(&s->activeBeatboxBypass, 0);
    atomic_init(&s->pendingBeatboxBypass, 0);
    atomic_init(&s->formantLookahead, 0);
    atomic_init(&s->activeFormantLookahead, 0);
    atomic_init(&s->desiredSeq, 0u);
    atomic_init(&s->builtSeq, 0u);
    atomic_init(&s->activeFft, s->targetFft);
    atomic_init(&s->activeOsamp, s->targetOsamp);
    atomic_init(&s->pendingFft, s->targetFft);
    atomic_init(&s->pendingOsamp, s->targetOsamp);
    s->priming = NULL;
    s->primeNeed = 0;
    s->primeRemaining = 0;
    s->primeFed = 0;
    s->primeBaseAbs = 0;
    s->primingFft = s->targetFft;
    s->primingOsamp = s->targetOsamp;
    s->primingMotor = PL_VOICE_MOTOR_VOCODER;
    s->primingBeatboxBypass = 0;
    s->histAbs = 0;
    s->lastPrimeChunk = 0;
    s->testFailBuilds = 0;
    s->buildCount = 0;
    atomic_init(&s->harmonyPanActive, 0);
    atomic_init(&s->unisonMode, PL_UNISON_OFF);
    atomic_init(&s->unisonMonoMode, 0);
    /* WP-100c: Portamento-Default ist Off (-1), NICHT 0 (Overlap). */
    atomic_init(&s->portamentoMode, PL_PORTAMENTO_OFF);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        atomic_init(&s->voiceNote[v], -1);
        atomic_init(&s->voiceVelocity[v], 127);
        atomic_init(&s->voiceIsClone[v], 0);
        /* WP-46 Schritt 5: Override startet neutral (ungueltig). */
        atomic_init(&s->ovrValid[v], 0);
        atomic_init(&s->ovrFactor[v], 1.0f);
        atomic_init(&s->harmonyPan[v], 0.0f);
    }

    return s;
}

void pl_poly_swap_destroy(PL_PolySwap** sp)
{
    PL_PolySwap* s;
    PL_PolyEngine* p;
    PL_PolyEngine* r;
    int ch;

    if (sp == NULL || *sp == NULL)
        return;
    s = *sp;

    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_destroy(&a);
    }
    if (s->fading != NULL)
        pl_poly_engine_destroy(&s->fading);
    if (s->priming != NULL)
        pl_poly_engine_destroy(&s->priming);
    p = atomic_load(&s->pending);
    if (p != NULL)
        pl_poly_engine_destroy(&p);
    r = atomic_load(&s->retired);
    if (r != NULL)
        pl_poly_engine_destroy(&r);

    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        free(s->scratchA[ch]);
        free(s->scratchB[ch]);
        free(s->hist[ch]);
    }
    free(s);
    *sp = NULL;
}

void pl_poly_swap_prepare(PL_PolySwap* s, double sampleRate, int nChannels,
                          int maxBlock, int fftSize, int osamp, int maxVoices)
{
    int ch, v;

    if (s == NULL)
        return;

    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_MAX_CHANNELS) nChannels = PL_MAX_CHANNELS;
    if (maxBlock < PL_POLY_FRAME_SIZE) maxBlock = PL_POLY_FRAME_SIZE;

    s->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    s->nChannels  = nChannels;
    s->maxBlock   = maxBlock;
    PL_POLY_STORE_RLX(&s->maxVoices, (maxVoices < 1) ? 1
                  : (maxVoices > PL_MAX_VOICES) ? PL_MAX_VOICES : maxVoices);

    s->fadeSamples = (int)(PL_SWAP_FADE_MS * 0.001f * (float)s->sampleRate + 0.5f);
    if (s->fadeSamples < 1) s->fadeSamples = 1;

    /* Puffer (neu) allokieren. */
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        free(s->scratchA[ch]);
        free(s->scratchB[ch]);
        free(s->hist[ch]);
        s->scratchA[ch] = (float*)malloc((size_t)maxBlock * sizeof(float));
        s->scratchB[ch] = (float*)malloc((size_t)maxBlock * sizeof(float));
        s->hist[ch]     = (float*)calloc((size_t)PL_SWAP_HIST_LEN, sizeof(float));
    }
    s->histPos = 0;
    s->histCount = 0;
    s->histAbs = 0;
    s->lastPrimeChunk = 0;

    /* Alte Instanzen sicher freigeben (prepare = voller Neustart). */
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_destroy(&a);
    }
    if (s->fading != NULL)
        pl_poly_engine_destroy(&s->fading);
    if (s->priming != NULL)
        pl_poly_engine_destroy(&s->priming);
    s->priming = NULL;
    s->primeRemaining = 0;
    s->primeNeed = 0;
    s->primeFed = 0;
    {
        PL_PolyEngine* p = atomic_exchange(&s->pending, NULL);
        if (p != NULL) pl_poly_engine_destroy(&p);
        p = atomic_exchange(&s->retired, NULL);
        if (p != NULL) pl_poly_engine_destroy(&p);
    }
    s->fading = NULL;
    s->fadePos = 0;
    atomic_store(&s->fadingFlag, 0);

    /* Noten-Spiegel leeren, BEVOR die Engine gebaut wird. Der Faktor-Override
     * startet ebenfalls neutral; REFERENCE setzt ihn im ersten Audioblock. */
    for (v = 0; v < PL_MAX_VOICES; v++) {
        atomic_store(&s->voiceNote[v], -1);
        atomic_store(&s->voiceVelocity[v], 127);
        PL_POLY_STORE_RLX(&s->ovrValid[v], 0);
        PL_POLY_STORE_RLX(&s->ovrFactor[v], 1.0f);
    }

    s->targetFft   = clamp_fft(fftSize);
    s->targetOsamp = clamp_osamp(osamp);
    s->fftSize     = s->targetFft;
    s->osamp       = s->targetOsamp;

    /* WP-48b: Ein vor prepare() gesetzter Motor-Wunsch bleibt erhalten und
     * wird in die Startkonfiguration uebernommen (Instanz wendet die Requests
     * VOR pl_poly_swap_prepare an). */
    {
        const int dm = atomic_load_explicit(&s->desiredMotor,
                                            memory_order_relaxed);
        const int startMotor =
            (dm == PL_VOICE_MOTOR_PSOLA || dm == PL_VOICE_MOTOR_PSYNC
             || dm == PL_VOICE_MOTOR_WSOLA || dm == PL_VOICE_MOTOR_MULTIRES)
                ? dm : PL_VOICE_MOTOR_VOCODER;

        /* Wunsch == gebauter Zustand: kein offener Reconfigure-Wunsch. */
        atomic_store(&s->desiredFft, s->fftSize);
        atomic_store(&s->desiredOsamp, s->osamp);
        atomic_store(&s->desiredMotor, startMotor);
        atomic_store(&s->desiredSeq, 0u);
        atomic_store(&s->builtSeq, 0u);

        /* Initiale Engine ist sofort aktiv -> gemeldete Konfiguration =
         * Startkonfig. */
        atomic_store(&s->activeFft, s->fftSize);
        atomic_store(&s->activeOsamp, s->osamp);
        atomic_store(&s->pendingFft, s->fftSize);
        atomic_store(&s->pendingOsamp, s->osamp);
        atomic_store(&s->activeMotor, startMotor);
        atomic_store(&s->pendingMotor, startMotor);
        {
            const int bb = atomic_load_explicit(&s->beatboxBypass,
                                                memory_order_relaxed) ? 1 : 0;
            atomic_store(&s->activeBeatboxBypass, bb);
            atomic_store(&s->pendingBeatboxBypass, bb);
            atomic_store(&s->activeFormantLookahead,
                atomic_load_explicit(&s->formantLookahead,
                                     memory_order_relaxed) ? 1 : 0);
        }

        {
            PL_PolyEngine* na = build_engine(s, s->fftSize, s->osamp,
                                             startMotor);
            PL_POLY_ACTIVE_STORE(s, na);
            s->prepared = (na != NULL);
        }
    }
}

void pl_poly_swap_reset(PL_PolySwap* s)
{
    if (s == NULL)
        return;
    /* Paket F.1a: s->modWheel nicht nullen - das Hardware-Mod-Wheel bleibt ueber
     * Transport-/Audio-Resets hinweg stehen (Initialisierung auf 0 in create()). */
    PL_POLY_STORE_RLX(&s->channelPressure, 0.0f);
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_reset(a);
    }
    if (s->fading != NULL)
        pl_poly_engine_reset(s->fading);
    s->fadePos = 0;
    s->histPos = 0;
    s->histCount = 0;
    s->histAbs = 0;
    s->lastPrimeChunk = 0;
    if (s->hist[0] != NULL) {
        int ch;
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
            memset(s->hist[ch], 0, (size_t)PL_SWAP_HIST_LEN * sizeof(float));
    }
}

void pl_poly_swap_set_enabled(PL_PolySwap* s, int enabled)
{
    int on = enabled ? 1 : 0;
    if (s == NULL)
        return;
    if (PL_POLY_LOAD_RLX(&s->enabled) == on)
        return;
    PL_POLY_STORE_RLX(&s->enabled, on);
    /* Beim Einschalten wird ein bereits hinterlegter Wunsch vom naechsten
     * Service (collect_garbage) abgearbeitet; hier wird nichts gebaut. */
}

/* ------------------------------------------------------------------------- */
/*                              Parameter                                    */
/* ------------------------------------------------------------------------- */

void pl_poly_swap_set_max_voices(PL_PolySwap* s, int maxVoices)
{
    if (s == NULL) return;
    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;
    PL_POLY_STORE_RLX(&s->maxVoices, maxVoices);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_max_voices(a, maxVoices); }
}

void pl_poly_swap_set_mix_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    PL_POLY_STORE_RLX(&s->mixMode, mode);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_mix_mode(a, mode); }
}

void pl_poly_swap_set_dry_wet(PL_PolySwap* s, float wet01)
{
    if (s == NULL) return;
    PL_POLY_STORE_RLX(&s->dryWet, wet01);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_dry_wet(a, wet01); }
}

void pl_poly_swap_set_spread(PL_PolySwap* s, float spread01)
{
    if (s == NULL) return;
    PL_POLY_STORE_RLX(&s->spread, spread01);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_spread(a, spread01); }
}

void pl_poly_swap_set_reference(PL_PolySwap* s, int refMode)
{
    if (s == NULL) return;
    PL_POLY_STORE_RLX(&s->refMode, refMode);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_reference(a, refMode); }
}

void pl_poly_swap_set_a4(PL_PolySwap* s, float a4Hz)
{
    if (s == NULL) return;
    /* WP-32b: nur den atomaren Spiegel setzen. Die aktive Engine wird am
     * Blockanfang von pl_poly_swap_process() aus dem Spiegel versorgt
     * (Audio-Thread besitzt die Engine-Writes -> kein data race). */
    PL_POLY_STORE_RLX(&s->a4, a4Hz);
}

void pl_poly_swap_set_fixed_reference_note(PL_PolySwap* s, int note)
{
    if (s == NULL) return;
    if (note < 0)   note = 0;
    if (note > 127) note = 127;
    /* WP-32b: nur Spiegel; die aktive Engine folgt am Blockanfang. */
    PL_POLY_STORE_RLX(&s->fixedReferenceNote, note);
}

void pl_poly_swap_set_detected_f0_ex(PL_PolySwap* s, float f0,
                                     int voiced, int onset)
{
    PL_PolyEngine* pend;
    int vFlag;
    if (s == NULL) return;
    vFlag = voiced ? 1 : 0;
    PL_POLY_STORE_RLX(&s->detF0, f0);
    PL_POLY_STORE_RLX(&s->detVoiced, vFlag);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL)
          pl_poly_engine_set_detected_f0_ex(a, f0, vFlag, onset); }
    /* Wartende Instanz mitziehen (fuer einen knapp folgenden Tausch). */
    pend = atomic_load_explicit(&s->pending, memory_order_relaxed);
    if (pend != NULL)
        pl_poly_engine_set_detected_f0_ex(pend, f0, vFlag, onset);
}

void pl_poly_swap_set_detected_f0(PL_PolySwap* s, float f0, int voiced)
{
    pl_poly_swap_set_detected_f0_ex(s, f0, voiced, 0);
}

void pl_poly_swap_set_glide_ms(PL_PolySwap* s, float ms)
{
    if (s == NULL) return;
    PL_POLY_STORE_RLX(&s->glideMs, ms);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_glide_ms(a, ms); }
}

/* --- WP-92: Choir Tone & Portamento --------------------------------------- */

void pl_poly_swap_set_choir_bass_db(PL_PolySwap* s, float db)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    PL_POLY_STORE_RLX(&s->choirBassDb, db);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_choir_bass_db(a, db);
}

float pl_poly_swap_get_choir_bass_db(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->choirBassDb)
                       : 0.0f;
}

void pl_poly_swap_set_choir_air_db(PL_PolySwap* s, float db)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    PL_POLY_STORE_RLX(&s->choirAirDb, db);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_choir_air_db(a, db);
}

float pl_poly_swap_get_choir_air_db(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->choirAirDb)
                       : 0.0f;
}

void pl_poly_swap_set_portamento_mode(PL_PolySwap* s, int mode)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    if (mode < PL_PORTAMENTO_OFF)    mode = PL_PORTAMENTO_OFF;
    if (mode > PL_PORTAMENTO_ALWAYS) mode = PL_PORTAMENTO_ALWAYS;
    PL_POLY_STORE_RLX(&s->portamentoMode, mode);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_portamento_mode(a, mode);
}

int pl_poly_swap_get_portamento_mode(const PL_PolySwap* s)
{
    return (s != NULL)
        ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->portamentoMode)
        : PL_PORTAMENTO_OFF;
}

/* WP-100: Unison-Betriebsart spiegeln und an die aktive Engine weiterreichen. */
void pl_poly_swap_set_unison_mode(PL_PolySwap* s, int mode, int monoMode)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    if (mode < PL_UNISON_OFF) mode = PL_UNISON_OFF;
    if (mode > PL_UNISON_MAX) mode = PL_UNISON_MAX;
    PL_POLY_STORE_RLX(&s->unisonMode, mode);
    PL_POLY_STORE_RLX(&s->unisonMonoMode, (monoMode != 0) ? 1 : 0);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_unison_mode(a, mode, monoMode);
}

int pl_poly_swap_get_unison_mode(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->unisonMode)
                       : PL_UNISON_OFF;
}

/* Noten-/Clone-Spiegel fuer den Reconfigure-Neuaufbau. Nur im Unison-Betrieb
 * benutzt; in Off (1x) bleibt exakt das bisherige Spiegelverhalten. */
static void sync_voice_mirror(PL_PolySwap* s, const PL_PolyEngine* a)
{
    int v;
    if (s == NULL || a == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        int note = -1, clone = 0;
        if (pl_poly_engine_voice_state(a, v) == PL_VOICE_ACTIVE
            || pl_poly_engine_voice_state(a, v) == PL_VOICE_PRIMING) {
            note = pl_poly_engine_voice_note(a, v);
            clone = pl_poly_engine_voice_is_clone(a, v);
        }
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceIsClone[v], clone,
                              memory_order_relaxed);
    }
}

void pl_poly_swap_set_formant_shift(PL_PolySwap* s, double ratio)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    PL_POLY_STORE_RLX(&s->formantShift, ratio);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_formant_shift(a, ratio);
}

void pl_poly_swap_set_formant_mix(PL_PolySwap* s, double mix)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0;
    if (mix < 0.0) mix = 0.0;
    if (mix > 1.0) mix = 1.0;
    PL_POLY_STORE_RLX(&s->formantMix, mix);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_formant_mix(a, mix);
}

double pl_poly_swap_get_formant_mix(const PL_PolySwap* s)
{
    if (s == NULL)
        return 1.0;
    return PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->formantMix);
}

/* --- WP-82/WP-99c: Voice-Humanizing --------------------------------------- */

void pl_poly_swap_set_humanize(PL_PolySwap* s, const PL_HumanizeParams* p)
{
    PL_PolyEngine* a;
    if (s == NULL || p == NULL)
        return;
    PL_POLY_STORE_RLX(&s->humAmount, p->amount);
    PL_POLY_STORE_RLX(&s->humTimingMs, p->timingMs);
    PL_POLY_STORE_RLX(&s->humDetuneCents, p->detuneCents);
    PL_POLY_STORE_RLX(&s->humScoop, p->scoop);
    PL_POLY_STORE_RLX(&s->humDynamics, p->dynamics);
    PL_POLY_STORE_RLX(&s->humFormantSpreadPct, p->formantSpreadPct);
    PL_POLY_STORE_RLX(&s->humRetriggerMs, p->retriggerMs);
    PL_POLY_STORE_RLX(&s->humVoiceCharPct, p->voiceCharacterPct);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_humanize(a, p);
}

void pl_poly_swap_get_humanize_telemetry(const PL_PolySwap* s,
                                         float* outCents8,
                                         float* outDelayMs8,
                                         float* outFormantPct,
                                         float* outGain)
{
    PL_PolyEngine* a;
    a = (s != NULL) ? PL_POLY_ACTIVE_LOAD((PL_PolySwap*)s) : NULL;
    if (a == NULL) {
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
    pl_poly_engine_get_humanize_telemetry(a, outCents8, outDelayMs8,
                                          outFormantPct, outGain);
}

void pl_poly_swap_set_formant_model(PL_PolySwap* s, int modelIndex)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    if (modelIndex < 0)
        modelIndex = 0;
    PL_POLY_STORE_RLX(&s->formantModel, modelIndex);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_formant_model(a, modelIndex);
}

int pl_poly_swap_get_formant_model(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->formantModel) : 0;
}

/* WP-62-Rest: LPC-Ordnung. Atomarer Spiegel; neu gebaute Engines erben den
 * Wert, die aktive Engine bekommt ihn sofort (nur Schleifengrenzen). */
void pl_poly_swap_set_lpc_order(PL_PolySwap* s, int order)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    PL_POLY_STORE_RLX(&s->lpcOrder, order);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_lpc_order(a, order);
}

int pl_poly_swap_get_lpc_order(const PL_PolySwap* s)
{
    if (s == NULL)
        return PL_LPC_ORDER;
    return PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->lpcOrder);
}

double pl_poly_swap_get_formant_shift(const PL_PolySwap* s)
{
    if (s == NULL)
        return 1.0;
    return PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->formantShift);
}

void pl_poly_swap_set_formant_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;
    PL_POLY_STORE_RLX(&s->formantMode, mode);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_formant_mode(a, mode); }
}

void pl_poly_swap_set_phase_lock_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    PL_POLY_STORE_RLX(&s->phaseLock, mode);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_phase_lock_mode(a, mode); }
}

void pl_poly_swap_set_pitch_offset_semitones(PL_PolySwap* s, float semitones)
{
    if (s == NULL) return;
    PL_POLY_STORE_RLX(&s->pitchOffsetSemis, semitones);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL)
          pl_poly_engine_set_pitch_offset_semitones(a, semitones); }
}

void pl_poly_swap_set_velocity_depth(PL_PolySwap* s, float depth01)
{
    if (s == NULL) return;
    if (!isfinite(depth01) || depth01 < 0.0f) depth01 = 0.0f;
    if (depth01 > 1.0f) depth01 = 1.0f;
    PL_POLY_STORE_RLX(&s->velocityDepth, depth01);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_velocity_depth(a, depth01); }
}

void pl_poly_swap_set_mod_depth_cents(PL_PolySwap* s, float cents)
{
    if (s == NULL) return;
    if (!isfinite(cents) || cents < 0.0f) cents = 0.0f;
    if (cents > 200.0f) cents = 200.0f;
    PL_POLY_STORE_RLX(&s->modDepthCents, cents);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_mod_depth_cents(a, cents); }
}

void pl_poly_swap_set_aftertouch_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    if (mode < PL_AFTERTOUCH_OFF || mode > PL_AFTERTOUCH_VIBRATO)
        mode = PL_AFTERTOUCH_OFF;
    PL_POLY_STORE_RLX(&s->aftertouchMode, mode);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_aftertouch_mode(a, mode); }
}

void pl_poly_swap_set_mod_wheel(PL_PolySwap* s, float val01)
{
    if (s == NULL) return;
    if (!isfinite(val01) || val01 < 0.0f) val01 = 0.0f;
    if (val01 > 1.0f) val01 = 1.0f;
    PL_POLY_STORE_RLX(&s->modWheel, val01);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_mod_wheel(a, val01); }
}

void pl_poly_swap_set_channel_pressure(PL_PolySwap* s, float val01)
{
    if (s == NULL) return;
    if (!isfinite(val01) || val01 < 0.0f) val01 = 0.0f;
    if (val01 > 1.0f) val01 = 1.0f;
    PL_POLY_STORE_RLX(&s->channelPressure, val01);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_channel_pressure(a, val01); }
}

void pl_poly_swap_set_poly_aftertouch(PL_PolySwap* s, int note, float val01)
{
    if (s == NULL) return;
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_poly_aftertouch(a, note, val01); }
}

void pl_poly_swap_set_env_adsr(PL_PolySwap* s, float attackMs, float decayMs,
                               float sustainPct, float releaseMs)
{
    PL_PolyEngine* a;
    PL_PolyEngine* pend;
    if (s == NULL)
        return;
    if (!isfinite(attackMs) || attackMs < 0.0f) attackMs = 0.0f;
    if (attackMs > 2000.0f) attackMs = 2000.0f;
    if (!isfinite(decayMs) || decayMs < 0.0f) decayMs = 0.0f;
    if (decayMs > 2000.0f) decayMs = 2000.0f;
    if (!isfinite(sustainPct) || sustainPct < 0.0f) sustainPct = 0.0f;
    if (sustainPct > 100.0f) sustainPct = 100.0f;
    if (!isfinite(releaseMs) || releaseMs < 20.0f) releaseMs = 20.0f;
    if (releaseMs > 4000.0f) releaseMs = 4000.0f;
    PL_POLY_STORE_RLX(&s->envAttackMs, attackMs);
    PL_POLY_STORE_RLX(&s->envDecayMs, decayMs);
    PL_POLY_STORE_RLX(&s->envSustainPct, sustainPct);
    PL_POLY_STORE_RLX(&s->envReleaseMs, releaseMs);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_env_adsr(a, attackMs, decayMs, sustainPct,
                                    releaseMs);
    pend = atomic_load_explicit(&s->pending, memory_order_relaxed);
    if (pend != NULL)
        pl_poly_engine_set_env_adsr(pend, attackMs, decayMs, sustainPct,
                                    releaseMs);
}

void pl_poly_swap_set_harmony_env_enabled(PL_PolySwap* s, int enabled)
{
    PL_PolyEngine* a;
    PL_PolyEngine* pend;
    if (s == NULL)
        return;
    enabled = enabled ? 1 : 0;
    PL_POLY_STORE_RLX(&s->harmonyEnvEnabled, enabled);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_harmony_env_enabled(a, enabled);
    pend = atomic_load_explicit(&s->pending, memory_order_relaxed);
    if (pend != NULL)
        pl_poly_engine_set_harmony_env_enabled(pend, enabled);
}

void pl_poly_swap_retrigger_harmony_slots(PL_PolySwap* s, uint16_t slotMask)
{
    PL_PolyEngine* a;
    if (s == NULL || slotMask == 0u)
        return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_retrigger_harmony_slots(a, slotMask);
}

void pl_poly_swap_set_dry_override(PL_PolySwap* s, const float* dryMono,
                                   int nSamples)
{
    if (s == NULL)
        return;
    if (dryMono == NULL || nSamples <= 0) {
        s->dryOverride = NULL;
        s->dryOverrideLen = 0;
    } else {
        s->dryOverride = dryMono;
        s->dryOverrideLen = nSamples;
    }
}

void pl_poly_swap_set_gate_override(PL_PolySwap* s, int wish)
{
    if (s == NULL) return;
    if (wish != PL_POLY_GATE_FORCE_OPEN && wish != PL_POLY_GATE_FORCE_CLOSED
        && wish != PL_POLY_GATE_FROM_VOICED)
        wish = PL_POLY_GATE_NEUTRAL;
    PL_POLY_STORE_RLX(&s->gateOverride, wish);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_gate_override(a, wish); }
}

void pl_poly_swap_set_voice_ceiling(PL_PolySwap* s, int ceiling)
{
    if (s == NULL) return;
    if (ceiling < 0) ceiling = 0;
    if (ceiling > PL_MAX_VOICES) ceiling = PL_MAX_VOICES;
    PL_POLY_STORE_RLX(&s->voiceCeiling, ceiling);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_voice_ceiling(a, ceiling); }
}

/* WP-46 Schritt 5: nur der atomare Spiegel. Die aktive Engine wird zu Beginn
 * von pl_poly_swap_process() im Audio-Thread versorgt (kein Schreibzugriff
 * aus dem Control-Thread auf Engine-Felder). */
void pl_poly_swap_set_voice_factor_override(PL_PolySwap* s, int voice,
                                            float factor, int valid)
{
    if (s == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return;
    if (!valid || !isfinite(factor) || factor <= 0.0f) {
        valid  = 0;
        factor = 1.0f;
    }
    PL_POLY_STORE_RLX(&s->ovrFactor[voice], factor);
    PL_POLY_STORE_RLX(&s->ovrValid[voice], valid);
}

void pl_poly_swap_set_harmony_voices(PL_PolySwap* s, int nVoices,
                                     const int* targetNotes,
                                     const float* factors)
{
    PL_PolyEngine* a;
    int v, maxV;

    if (s == NULL)
        return;
    if (targetNotes == NULL || factors == NULL)
        nVoices = 0;
    if (nVoices < 0)
        nVoices = 0;
    maxV = PL_POLY_LOAD_RLX(&s->maxVoices);
    if (maxV > PL_MAX_VOICES) maxV = PL_MAX_VOICES;
    if (nVoices > maxV)
        nVoices = maxV;

    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (v < nVoices) {
            const float f = factors[v];
            PL_POLY_STORE_RLX(&s->ovrFactor[v], f);
            PL_POLY_STORE_RLX(&s->ovrValid[v], 1);
            atomic_store_explicit(&s->voiceNote[v],
                (targetNotes[v] >= 0 && targetNotes[v] <= 127)
                    ? targetNotes[v] : -1,
                memory_order_relaxed);
            atomic_store_explicit(&s->voiceVelocity[v], 127,
                                  memory_order_relaxed);
        } else {
            PL_POLY_STORE_RLX(&s->ovrFactor[v], 1.0f);
            PL_POLY_STORE_RLX(&s->ovrValid[v], 0);
            atomic_store_explicit(&s->voiceNote[v], -1,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->voiceVelocity[v], 127,
                                  memory_order_relaxed);
        }
    }

    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_harmony_voices(a, nVoices, targetNotes, factors);
}

void pl_poly_swap_clear_harmony_voices(PL_PolySwap* s)
{
    PL_PolyEngine* a;
    int v;

    if (s == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        PL_POLY_STORE_RLX(&s->ovrFactor[v], 1.0f);
        PL_POLY_STORE_RLX(&s->ovrValid[v], 0);
        atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], 127,
                              memory_order_relaxed);
        PL_POLY_STORE_RLX(&s->harmonyPan[v], 0.0f);
    }
    PL_POLY_STORE_RLX(&s->harmonyPanActive, 0);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_poly_engine_clear_harmony_voices(a);
        pl_poly_engine_clear_harmony_pans(a);
    }
}

void pl_poly_swap_set_harmony_pans(PL_PolySwap* s, int nVoices,
                                   const float* pans)
{
    PL_PolyEngine* a;
    int v;

    if (s == NULL)
        return;
    if (pans == NULL)
        nVoices = 0;
    if (nVoices < 0)
        nVoices = 0;
    if (nVoices > PL_MAX_VOICES)
        nVoices = PL_MAX_VOICES;

    for (v = 0; v < PL_MAX_VOICES; ++v) {
        float p = (v < nVoices) ? pans[v] : 0.0f;
        if (!isfinite(p))
            p = 0.0f;
        if (p < -1.0f) p = -1.0f;
        if (p >  1.0f) p =  1.0f;
        PL_POLY_STORE_RLX(&s->harmonyPan[v], p);
    }
    PL_POLY_STORE_RLX(&s->harmonyPanActive, (nVoices > 0) ? 1 : 0);

    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        if (nVoices > 0)
            pl_poly_engine_set_harmony_pans(a, nVoices, pans);
        else
            pl_poly_engine_clear_harmony_pans(a);
    }
}

void pl_poly_swap_clear_harmony_pans(PL_PolySwap* s)
{
    PL_PolyEngine* a;
    int v;

    if (s == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        PL_POLY_STORE_RLX(&s->harmonyPan[v], 0.0f);
    PL_POLY_STORE_RLX(&s->harmonyPanActive, 0);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_clear_harmony_pans(a);
}

/* ------------------------------------------------------------------------- */
/*                              Note-Events                                  */
/* ------------------------------------------------------------------------- */

void pl_poly_swap_note_on(PL_PolySwap* s, int note, int velocity)
{
    int v;
    if (s == NULL)
        return;
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        v = (a != NULL)
            ? pl_poly_engine_note_on(a, note, velocity) : -1;
    }
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], velocity, memory_order_relaxed);
    }
}

int pl_poly_swap_note_takeover_vel(PL_PolySwap* s, int note, int velocity)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL)
        return -1;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a == NULL)
        return -1;
    v = pl_poly_engine_note_takeover_vel(a, note, velocity);
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], velocity, memory_order_relaxed);
    }
    return v;
}

int pl_poly_swap_note_takeover(PL_PolySwap* s, int note)
{
    return pl_poly_swap_note_takeover_vel(s, note, 127);
}

void pl_poly_swap_note_off(PL_PolySwap* s, int note)
{
    int v;
    if (s == NULL)
        return;
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_note_off(a, note); }
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (atomic_load_explicit(&s->voiceNote[v], memory_order_relaxed) == note) {
            atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
            atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
        }
    }
}

void pl_poly_swap_all_notes_off(PL_PolySwap* s)
{
    int v;
    if (s == NULL)
        return;
    PL_POLY_STORE_RLX(&s->channelPressure, 0.0f);
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_all_notes_off(a); }
    for (v = 0; v < PL_MAX_VOICES; v++) {
        atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
    }
}

void pl_poly_swap_hold_note(PL_PolySwap* s, int note)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL)
        return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a == NULL)
        return;
    v = pl_poly_engine_hold_note(a, note);
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
    }
}

void pl_poly_swap_release_hold(PL_PolySwap* s, int note)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL)
        return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_release_hold(a, note);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (atomic_load_explicit(&s->voiceNote[v], memory_order_relaxed) == note)
            atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
    }
}

void pl_poly_swap_snap_factors(PL_PolySwap* s)
{
    if (s == NULL)
        return;
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL) {
            int v;
            /* Der Snap muss den aktuellen Override-Spiegel sehen; die
             * Block-Anwendung in process() laeuft erst spaeter (WP-46 S5). */
            for (v = 0; v < PL_MAX_VOICES; v++)
                pl_poly_engine_set_voice_factor_override(a, v,
                    PL_POLY_LOAD_RLX(&s->ovrFactor[v]),
                    PL_POLY_LOAD_RLX(&s->ovrValid[v]));
            pl_poly_engine_snap_factors(a);
        }
    }
}

/* ------------------------------------------------------------------------- */
/*                              Latenz / Swap                                */
/* ------------------------------------------------------------------------- */

int pl_poly_swap_get_latency(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    PL_PolyEngine* a;
    int fft;
    if (m == NULL)
        return pl_latency_samples(PL_POLY_FFT_SIZE);
    /* WP-48b: Die gemeldete Latenz ist die der AKTIVEN Engine (sie kennt ihren
     * Motor). Waehrend Priming/Fade bleibt das die alte Engine. */
    a = PL_POLY_ACTIVE_LOAD(m);
    if (a != NULL)
        return pl_poly_engine_get_latency(a);
    fft = atomic_load_explicit(&m->activeFft, memory_order_acquire);
    if (fft <= 0)
        fft = PL_POLY_FFT_SIZE;
    return pl_latency_samples(fft);
}

int pl_poly_swap_active_fft(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    return (m != NULL)
        ? atomic_load_explicit(&m->activeFft, memory_order_acquire) : 0;
}

int pl_poly_swap_active_osamp(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    return (m != NULL)
        ? atomic_load_explicit(&m->activeOsamp, memory_order_acquire) : 0;
}

int pl_poly_swap_last_prime_samples(const PL_PolySwap* s)
{
    return (s != NULL) ? s->lastPrimeChunk : 0;
}

int pl_poly_swap_prime_remaining(const PL_PolySwap* s)
{
    return (s != NULL) ? s->primeRemaining : 0;
}

int pl_poly_swap_is_fading(const PL_PolySwap* s)
{
    return (s != NULL) ? atomic_load(&((PL_PolySwap*)s)->fadingFlag) : 0;
}

int pl_poly_swap_desired_fft(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->desiredFft, memory_order_relaxed)
        : 0;
}

int pl_poly_swap_desired_osamp(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->desiredOsamp, memory_order_relaxed)
        : 0;
}

int pl_poly_swap_pending(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    unsigned want, done;
    if (m == NULL)
        return 0;
    want = atomic_load_explicit(&m->desiredSeq, memory_order_acquire);
    done = atomic_load_explicit(&m->builtSeq, memory_order_relaxed);
    /* Reine Gleichheit -> auch nach einem Seq-Ueberlauf korrekt (kein
     * "pending forever"). */
    return (want != done) ? 1 : 0;
}

void pl_poly_swap_test_fail_builds(PL_PolySwap* s, int count)
{
    if (s == NULL)
        return;
    s->testFailBuilds = (count > 0) ? count : 0;
}

unsigned pl_poly_swap_build_count(const PL_PolySwap* s)
{
    return (s != NULL) ? s->buildCount : 0u;
}

void pl_poly_swap_reconfigure(PL_PolySwap* s, int fftSize, int osamp)
{
    if (s == NULL)
        return;
    fftSize = clamp_fft(fftSize);
    osamp   = clamp_osamp(osamp);

    /* Unveraenderter Wunsch: nichts tun (kein redundanter Build, entspricht dem
     * frueheren Early-Return bei gleicher Konfiguration). */
    if (atomic_load_explicit(&s->desiredFft, memory_order_relaxed) == fftSize
        && atomic_load_explicit(&s->desiredOsamp, memory_order_relaxed) == osamp)
        return;

    /* Ausschliesslich den Wunsch hinterlegen. Kein Build, keine Entscheidung
     * anhand von s->fftSize. Die Reihenfolge (erst Werte, dann Seq mit Release)
     * stellt sicher, dass der Service mit dem neuen Seq auch die neuen Werte
     * sieht. Mehrere Aufrufe in kurzer Folge koalescieren; der zuletzt
     * gesetzte Wert gewinnt. */
    atomic_store_explicit(&s->desiredFft, fftSize, memory_order_relaxed);
    atomic_store_explicit(&s->desiredOsamp, osamp, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

void pl_poly_swap_set_motor(PL_PolySwap* s, int motor)
{
    if (s == NULL)
        return;
    if (motor < PL_VOICE_MOTOR_VOCODER || motor > PL_VOICE_MOTOR_MULTIRES)
        motor = PL_VOICE_MOTOR_VOCODER;
    if (atomic_load_explicit(&s->desiredMotor, memory_order_relaxed) == motor)
        return;
    atomic_store_explicit(&s->desiredMotor, motor, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

void pl_poly_swap_set_psync_window_ms(PL_PolySwap* s, int windowMs)
{
    if (s == NULL)
        return;
    if (windowMs < 1) windowMs = 1;
    if (windowMs > 1000) windowMs = 1000;
    if (atomic_load_explicit(&s->psyncWindowMs, memory_order_relaxed)
            == windowMs)
        return;
    atomic_store_explicit(&s->psyncWindowMs, windowMs, memory_order_relaxed);
    /* Fensterobergrenze bestimmt FFT-Groesse/Latenz -> Reconfigure-Wunsch. */
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

/* WP-96 Teil A: Detector Sync ist eine LATENZAENDERUNG und daher ein
 * Reconfigure-Wunsch (kein Live-Setter). Der Service baut die neue Engine mit
 * dem neuen syncDelaySamples; gemeldet wird die neue Latenz erst nach dem
 * Priming/Crossfade (pl_poly_swap_get_latency liest die AKTIVE Engine). */
void pl_poly_swap_set_detector_sync_ms(PL_PolySwap* s, float syncMs)
{
    float old;
    if (s == NULL)
        return;
    if (!isfinite(syncMs) || syncMs < 0.0f)
        syncMs = 0.0f;
    if (syncMs > PL_POLY_SYNC_MAX_MS)
        syncMs = PL_POLY_SYNC_MAX_MS;
    if (syncMs <= 0.5f)
        syncMs = 0.0f;
    old = atomic_load_explicit(&s->detectorSyncMs, memory_order_relaxed);
    if (fabsf(syncMs - old) <= 0.25f)
        return;
    atomic_store_explicit(&s->detectorSyncMs, syncMs, memory_order_relaxed);
    /* WP-96b: Der Manual-Regler wirkt nur im Modus MANUAL. In OFF/AUTO nie
     * einen Rebuild ausloesen. */
    if (atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed)
        == PL_POLY_SYNC_MANUAL)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

float pl_poly_swap_get_detector_sync_ms(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->detectorSyncMs,
                               memory_order_relaxed)
        : 0.0f;
}

/* WP-96b: Betriebsart wechseln. Der Modus bestimmt, ob und welches Ziel
 * wirkt; jede Aenderung kann die wirksame Latenz aendern -> Rebuild. */
void pl_poly_swap_set_detector_sync_mode(PL_PolySwap* s, int mode)
{
    int old;
    if (s == NULL)
        return;
    if (mode < PL_POLY_SYNC_OFF)
        mode = PL_POLY_SYNC_OFF;
    if (mode > PL_POLY_SYNC_MANUAL)
        mode = PL_POLY_SYNC_MANUAL;
    old = atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed);
    if (old == mode)
        return;
    atomic_store_explicit(&s->detectorSyncMode, mode, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_detector_sync_mode(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->detectorSyncMode,
                               memory_order_relaxed)
        : PL_POLY_SYNC_OFF;
}

/* WP-96b: Automatisches Ziel. Rebuild nur im AUTO-Modus und nur bei echter
 * Aenderung (> 0.25 ms); reine Profil-/Pitch-Min-Wechsel in OFF/MANUAL bleiben
 * damit rebuild-frei. */
void pl_poly_swap_set_detector_sync_auto_ms(PL_PolySwap* s, float autoMs)
{
    float old;
    if (s == NULL)
        return;
    if (!isfinite(autoMs) || autoMs < 0.0f)
        autoMs = 0.0f;
    if (autoMs > PL_POLY_SYNC_MAX_MS)
        autoMs = PL_POLY_SYNC_MAX_MS;
    if (autoMs <= 0.5f)
        autoMs = 0.0f;
    old = atomic_load_explicit(&s->detectorSyncAutoMs, memory_order_relaxed);
    if (fabsf(autoMs - old) <= 0.25f)
        return;
    atomic_store_explicit(&s->detectorSyncAutoMs, autoMs, memory_order_relaxed);
    if (atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed)
        == PL_POLY_SYNC_AUTO)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

float pl_poly_swap_get_detector_sync_auto_ms(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->detectorSyncAutoMs,
                               memory_order_relaxed)
        : 0.0f;
}

/* WP-96b: Freigabe fuer den aktiven Modus. Nur ein Wechsel ausserhalb von OFF
 * lohnt einen Rebuild; in OFF ist die Verzoegerung ohnehin 0. */
void pl_poly_swap_set_sync_active_for_mode(PL_PolySwap* s, int active)
{
    int old;
    if (s == NULL)
        return;
    active = active ? 1 : 0;
    old = atomic_load_explicit(&s->syncActiveForMode, memory_order_relaxed);
    if (old == active)
        return;
    atomic_store_explicit(&s->syncActiveForMode, active, memory_order_relaxed);
    if (atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed)
        != PL_POLY_SYNC_OFF)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_sync_active_for_mode(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->syncActiveForMode,
                               memory_order_relaxed)
        : 1;
}

/* WP-96 Teil B: Wet Attack Swell ist live-atomar (kein Rebuild, keine Latenz).
 * Der Spiegel wird von jeder neu gebauten Engine geerbt; die aktive Engine
 * erhaelt den Wert sofort. */
void pl_poly_swap_set_wet_attack_swell_ms(PL_PolySwap* s, float swellMs)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    if (!isfinite(swellMs) || swellMs < 0.0f)
        swellMs = 0.0f;
    if (swellMs > PL_POLY_SWELL_MAX_MS)
        swellMs = PL_POLY_SWELL_MAX_MS;
    if (swellMs <= 0.5f)
        swellMs = 0.0f;
    PL_POLY_STORE_RLX(&s->wetAttackSwellMs, swellMs);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_wet_attack_swell_ms(a, swellMs);
}

float pl_poly_swap_get_wet_attack_swell_ms(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->wetAttackSwellMs)
                       : 0.0f;
}

void pl_poly_swap_set_detector_driven(PL_PolySwap* s, int driven)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return;
    driven = driven ? 1 : 0;
    PL_POLY_STORE_RLX(&s->detectorDriven, driven);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL)
        pl_poly_engine_set_detector_driven(a, driven);
}

void pl_poly_swap_set_multires_short_fft(PL_PolySwap* s, int shortChoice)
{
    if (s == NULL)
        return;
    if (shortChoice < PL_MULTIRES_SHORT_AUTO) shortChoice = PL_MULTIRES_SHORT_AUTO;
    if (shortChoice > PL_MULTIRES_SHORT_MAX)  shortChoice = PL_MULTIRES_SHORT_MAX;
    if (atomic_load_explicit(&s->multiResShortFft, memory_order_relaxed)
            == shortChoice)
        return;
    atomic_store_explicit(&s->multiResShortFft, shortChoice, memory_order_relaxed);
    /* Rebuild nur ausloesen, wenn Multi-Res aktiv bzw. gewuenscht ist. */
    if (atomic_load_explicit(&s->desiredMotor, memory_order_relaxed)
            == PL_VOICE_MOTOR_MULTIRES)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_multires_short_fft(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->multiResShortFft,
                               memory_order_relaxed)
        : PL_MULTIRES_SHORT_AUTO;
}

void pl_poly_swap_set_multires_split_hz(PL_PolySwap* s, float splitHz)
{
    float clamped;
    if (s == NULL)
        return;
    if (!isfinite(splitHz) || splitHz <= 0.0f)
        clamped = PL_MULTIRES_DEFAULT_SPLIT_HZ;
    else if (splitHz < PL_MULTIRES_MIN_SPLIT_HZ)
        clamped = PL_MULTIRES_MIN_SPLIT_HZ;
    else if (splitHz > PL_MULTIRES_MAX_SPLIT_HZ)
        clamped = PL_MULTIRES_MAX_SPLIT_HZ;
    else
        clamped = splitHz;
    PL_POLY_STORE_RLX(&s->multiResSplitHz, clamped);
}

float pl_poly_swap_get_multires_split_hz(const PL_PolySwap* s)
{
    return (s != NULL)
        ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->multiResSplitHz)
        : PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

void pl_poly_swap_set_beatbox_bypass(PL_PolySwap* s, int mode)
{
    int old;
    if (s == NULL)
        return;
    if (mode < 0)
        mode = 0;
    if (mode > 1 + pl_beatbox_sep_model_count())
        mode = 1 + pl_beatbox_sep_model_count();
    old = atomic_load_explicit(&s->beatboxBypass, memory_order_relaxed);
    if (old == mode)
        return;
    atomic_store_explicit(&s->beatboxBypass, mode, memory_order_relaxed);
    /* Struktureller Umbau (Latenz 0 <-> +1024) NUR beim Wechsel zwischen
     * Aus (0) und An (>=1). Nativ <-> NN-Modelle laufen live im Audio-Thread
     * ueber pl_poly_engine_set_beatbox_bypass (kein Rebuild, keine Latenz). */
    if ((old == 0) != (mode == 0))
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_beatbox_bypass(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->activeBeatboxBypass,
                               memory_order_acquire)
        : 0;
}

void pl_poly_swap_set_formant_lookahead(PL_PolySwap* s, int enabled)
{
    int on = enabled ? 1 : 0;
    int old;
    if (s == NULL)
        return;
    old = atomic_load_explicit(&s->formantLookahead, memory_order_relaxed);
    if (old == on)
        return;
    atomic_store_explicit(&s->formantLookahead, on, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_formant_lookahead(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(
              &((PL_PolySwap*)s)->activeFormantLookahead,
              memory_order_acquire)
        : 0;
}

int pl_poly_swap_get_motor(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->activeMotor,
                               memory_order_acquire)
        : PL_VOICE_MOTOR_VOCODER;
}

int pl_poly_swap_desired_motor(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->desiredMotor,
                               memory_order_relaxed)
        : PL_VOICE_MOTOR_VOCODER;
}

/* Message-Thread-Service: baut in einer Schleife, bis Soll == Ist. Hoechstens
 * EIN Build pro Aufruf (nur ein pending-Slot); verbleibende Wuensche werden beim
 * naechsten Service abgearbeitet. Bei Fehlschlag bleibt der Wunsch bestehen
 * (builtSeq unveraendert, targetFft/Latenz unveraendert) und der naechste
 * Service-Versuch wiederholt ihn. Zwischenstaende werden uebersprungen, der
 * jeweils aktuelle Wunsch wird verwendet. */
static void run_build_service(PL_PolySwap* s)
{
    for (;;) {
        unsigned seq;
        int fft, os, motor;
        PL_PolyEngine* ne;

        if (!s->prepared || !PL_POLY_LOAD_RLX(&s->enabled))
            return;
        if (atomic_load(&s->fadingFlag))
            return;
        if (atomic_load_explicit(&s->pending, memory_order_relaxed) != NULL)
            return;
        if (atomic_load_explicit(&s->retired, memory_order_relaxed) != NULL)
            return;

        seq = atomic_load_explicit(&s->desiredSeq, memory_order_acquire);
        if (seq == atomic_load_explicit(&s->builtSeq, memory_order_relaxed))
            return;                          /* Soll == Ist */

        fft = atomic_load_explicit(&s->desiredFft, memory_order_relaxed);
        os  = atomic_load_explicit(&s->desiredOsamp, memory_order_relaxed);
        motor = atomic_load_explicit(&s->desiredMotor, memory_order_relaxed);

        /* Ein Build pro Service, auch wenn die (koalescierten) Wuensche wieder
         * auf die bereits gebaute Konfiguration zurueckfuehren (D2: genau ein
         * Build). Steady-State ohne neuen Wunsch kommt hier gar nicht an, weil
         * reconfigure() unveraenderte Wuensche dedupliziert. */
        ne = build_engine(s, fft, os, motor);
        if (ne == NULL) {
            /* Fehler: Wunsch + gemeldete Latenz bleiben unveraendert; der
             * naechste Service versucht es erneut. */
            return;
        }

        /* Build-Spiegel fortschreiben. Die GEMELDETE (aktive) Konfiguration
         * bleibt unveraendert, bis die neue Engine im Audio-Thread aktiviert
         * wird (nach vollstaendigem Priming). */
        s->fftSize     = fft;
        s->osamp       = os;
        s->targetFft   = fft;
        s->targetOsamp = os;
        atomic_store_explicit(&s->pendingFft, fft, memory_order_relaxed);
        atomic_store_explicit(&s->pendingOsamp, os, memory_order_relaxed);
        atomic_store_explicit(&s->pendingMotor, motor, memory_order_relaxed);
        atomic_store_explicit(&s->builtSeq, seq, memory_order_relaxed);
        atomic_store_explicit(&s->pending, ne, memory_order_release);
        return;                              /* ein Build pro Service */
    }
}

void pl_poly_swap_collect_garbage(PL_PolySwap* s)
{
    PL_PolyEngine* r;

    if (s == NULL)
        return;

    /* Ausgemusterte Instanz freigeben (nur hier, NIE im Audio-Thread). */
    r = atomic_exchange_explicit(&s->retired, NULL, memory_order_acquire);
    if (r != NULL)
        pl_poly_engine_destroy(&r);

    /* Offene Wuensche bis Soll == Ist abarbeiten. */
    run_build_service(s);
}

/* ------------------------------------------------------------------------- */
/*                              Verarbeitung                                 */
/* ------------------------------------------------------------------------- */

static void swap_forward_dry_override(PL_PolyEngine* e, const float* ov,
                                      int ovLen, int pos, int n)
{
    if (e == NULL)
        return;
    if (ov != NULL && ovLen > pos) {
        int len = ovLen - pos;
        if (len > n)
            len = n;
        pl_poly_engine_set_dry_override(e, ov + pos, len);
    } else {
        pl_poly_engine_set_dry_override(e, NULL, 0);
    }
}

void pl_poly_swap_process(PL_PolySwap* s, const float* const* in,
                          float* const* out, int nCh, int nSamples)
{
    int pos, ch;
    const float* dryOv = NULL;
    int dryOvLen = 0;

    if (s == NULL)
        return;

    /* WP-114: Der Dry-Override gilt genau fuer diesen process()-Aufruf. */
    dryOv = s->dryOverride;
    dryOvLen = s->dryOverrideLen;
    s->dryOverride = NULL;
    s->dryOverrideLen = 0;

    if (!s->prepared || PL_POLY_ACTIVE_LOAD(s) == NULL || nSamples <= 0)
        return;

    if (nCh < 1) nCh = 1;
    if (nCh > PL_MAX_CHANNELS) nCh = PL_MAX_CHANNELS;

    s->lastPrimeChunk = 0;

    /* WP-32b: blockgranulare Anwendung der Parameter, deren Engine-Felder
     * nicht atomar sind (a4, fixedReferenceNote). Der Control-Thread schreibt
     * nur die atomaren Spiegel; hier (Audio-Thread) werden sie genau einmal
     * pro Block auf die aktive Engine angewandt -> kein data race, Wirkung
     * spaetestens im naechsten Block. */
    {
        PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
        if (act != NULL) {
            int v;
            pl_poly_engine_set_a4(act, PL_POLY_LOAD_RLX(&s->a4));
            pl_poly_engine_set_fixed_reference_note(
                act, PL_POLY_LOAD_RLX(&s->fixedReferenceNote));
            pl_poly_engine_set_multires_split_hz(
                act, PL_POLY_LOAD_RLX(&s->multiResSplitHz));
            /* WP-96 Teil B: Live-Spiegel zusaetzlich blockweise nachziehen
             * (der Setter wirkt sofort; dies deckt eine gerade aktivierte
             * Engine im selben Block ab). */
            pl_poly_engine_set_wet_attack_swell_ms(
                act, PL_POLY_LOAD_RLX(&s->wetAttackSwellMs));
            pl_poly_engine_set_detector_driven(
                act, PL_POLY_LOAD_RLX(&s->detectorDriven));
            /* Paket H: Formant-Modell und Beatbox-Modus live spiegeln (nur
             * Zeiger/Index; kein Rebuild, keine Latenzaenderung). */
            pl_poly_engine_set_formant_model(
                act, PL_POLY_LOAD_RLX(&s->formantModel));
            /* Beatbox-Modus nur live setzen, solange beide Seiten AN sind
             * (Nativ <-> NN). Ein Wechsel Aus <-> An ist strukturell und
             * laeuft ueber Rebuild/Priming/Crossfade; ein sofortiges Umschalten
             * hier wuerde hoerbar springen. */
            {
                const int bbDesired =
                    PL_POLY_LOAD_RLX(&s->beatboxBypass);
                if (bbDesired != 0
                    && pl_poly_engine_get_beatbox_bypass(act) != 0)
                    pl_poly_engine_set_beatbox_bypass(act, bbDesired);
            }
            /* WP-46 S5: externen Faktor-Override einmal pro Block auf die
             * aktive Engine anwenden (auch eine gerade aktivierte neue
             * Engine erbt so den aktuellen Spiegel im selben Block). */
            for (v = 0; v < PL_MAX_VOICES; v++)
                pl_poly_engine_set_voice_factor_override(act, v,
                    PL_POLY_LOAD_RLX(&s->ovrFactor[v]),
                    PL_POLY_LOAD_RLX(&s->ovrValid[v]));
        }
    }

    /* (1) Priming/Aktivierung nur, wenn kein Fade laeuft.
     *     - Priming wird ueber mehrere Callbacks verteilt (max. maxBlock
     *       Samples je Callback); die alte Engine bleibt bis zum Ende allein
     *       hoerbar.
     *     - Aktivierung (active_fft + gemeldete Latenz) und Crossfade-Start
     *       erfolgen ERST, wenn primeRemaining == 0 ist. */
    if (s->fading == NULL) {
        /* (1a) Neue Instanz aus pending uebernehmen und Priming beginnen. */
        if (s->priming == NULL) {
            PL_PolyEngine* pend =
                atomic_load_explicit(&s->pending, memory_order_acquire);
            if (pend != NULL) {
                int pf = atomic_load_explicit(&s->pendingFft, memory_order_relaxed);
                int po = atomic_load_explicit(&s->pendingOsamp, memory_order_relaxed);
                int pm = atomic_load_explicit(&s->pendingMotor, memory_order_relaxed);
                atomic_store_explicit(&s->pending, NULL, memory_order_relaxed);
                begin_priming(s, pend, pf, po, pm);
            }
        }
        /* (1b) Genau ein budgetiertes Haeppchen je Callback: hoechstens
         * maxBlock UND hoechstens die tatsaechliche Callback-Laenge, damit der
         * Nachweis "pro Callback <= block" auch bei kleinen Host-Bloecken gilt
         * (prepare klemmt maxBlock intern auf mindestens FRAME). */
        if (s->priming != NULL) {
            int budget = (nSamples < s->maxBlock) ? nSamples : s->maxBlock;
            prime_step(s, budget);
            if (s->primeRemaining <= 0) {
                /* Priming fertig -> aktivieren und Crossfade starten. */
                atomic_store_explicit(&s->activeFft, s->primingFft,
                                      memory_order_release);
                atomic_store_explicit(&s->activeOsamp, s->primingOsamp,
                                      memory_order_release);
                atomic_store_explicit(&s->activeMotor, s->primingMotor,
                                      memory_order_release);
                atomic_store_explicit(&s->activeBeatboxBypass,
                                      s->primingBeatboxBypass,
                                      memory_order_release);
                atomic_store_explicit(&s->activeFormantLookahead,
                    pl_poly_engine_get_formant_lookahead(s->priming) ? 1 : 0,
                    memory_order_release);
                s->fading  = PL_POLY_ACTIVE_LOAD(s);
                s->fadeLen = s->fadeSamples;
                s->fadePos = 0;
                atomic_store_explicit(&s->fadingFlag, 1, memory_order_release);
                /* WP-32b: neue Engine mit Release veroeffentlichen. */
                PL_POLY_ACTIVE_STORE(s, s->priming);
                s->priming = NULL;
            }
        }
    }

    /* (2) Roh-Eingang in die Historie (VOR einem In-Place-Write). */
    hist_push(s, in, nCh, nSamples);

    /* (3) Verarbeitung. */
    if (s->fading == NULL) {
        PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
        swap_forward_dry_override(act, dryOv, dryOvLen, 0, nSamples);
        pl_poly_engine_process(act, in, out, nCh, nSamples);
        /* WP-100: Nur im Unison-Betrieb den Clone-Spiegel nachziehen; in
         * Off (1x) bleibt das Bestandsverhalten unveraendert. */
        if (PL_POLY_LOAD_RLX(&s->unisonMode) != PL_UNISON_OFF)
            sync_voice_mirror(s, act);
        return;
    }

    pos = 0;
    while (pos < nSamples) {
        int n = nSamples - pos;
        int i;
        const float* inSeg[PL_MAX_CHANNELS];
        float* aOut[PL_MAX_CHANNELS];
        float* bOut[PL_MAX_CHANNELS];

        if (n > s->maxBlock)
            n = s->maxBlock;

        for (ch = 0; ch < nCh; ch++) {
            inSeg[ch] = (in[ch] != NULL) ? in[ch] + pos : NULL;
            aOut[ch]  = s->scratchA[ch];
            bOut[ch]  = s->scratchB[ch];
        }
        /* Beide Engines verarbeiten das Segment (in-place-sicher, da in die
           Scratch-Puffer geschrieben wird und `in` noch roh ist). */
        {
            PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
            swap_forward_dry_override(act, dryOv, dryOvLen, pos, n);
            pl_poly_engine_process(act, inSeg, aOut, nCh, n);
        }
        swap_forward_dry_override(s->fading, dryOv, dryOvLen, pos, n);
        pl_poly_engine_process(s->fading, inSeg, bOut, nCh, n);

        for (i = 0; i < n; i++) {
            float t = (float)s->fadePos / (float)s->fadeLen;
            float sm;
            if (t > 1.0f) t = 1.0f;
            sm = t * t * (3.0f - 2.0f * t);          /* smoothstep */
            for (ch = 0; ch < nCh; ch++) {
                if (out[ch] != NULL)
                    out[ch][pos + i] = s->scratchA[ch][i] * sm
                                     + s->scratchB[ch][i] * (1.0f - sm);
            }
            if (s->fadePos < s->fadeLen)
                s->fadePos++;
        }
        pos += n;

        if (s->fadePos >= s->fadeLen) {
            /* Fade fertig: alte Engine ausmustern (Freigabe im Message-Thread). */
            atomic_store_explicit(&s->retired, s->fading, memory_order_release);
            s->fading = NULL;
            atomic_store_explicit(&s->fadingFlag, 0, memory_order_release);

            /* Rest des Blocks direkt mit der neuen Engine. */
            if (pos < nSamples) {
                const float* remIn[PL_MAX_CHANNELS];
                float* remOut[PL_MAX_CHANNELS];
                for (ch = 0; ch < nCh; ch++) {
                    remIn[ch]  = (in[ch] != NULL) ? in[ch] + pos : NULL;
                    remOut[ch] = (out[ch] != NULL) ? out[ch] + pos : NULL;
                }
                {
                    PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
                    swap_forward_dry_override(act, dryOv, dryOvLen, pos,
                                              nSamples - pos);
                    pl_poly_engine_process(act, remIn, remOut, nCh,
                                           nSamples - pos);
                }
            }
            if (PL_POLY_LOAD_RLX(&s->unisonMode) != PL_UNISON_OFF) {
                PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
                sync_voice_mirror(s, act);
            }
            return;
        }
    }
    if (PL_POLY_LOAD_RLX(&s->unisonMode) != PL_UNISON_OFF) {
        PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
        sync_voice_mirror(s, act);
    }
}

/* ------------------------------------------------------------------------- */
/*                              Diagnose                                     */
/* ------------------------------------------------------------------------- */

int pl_poly_swap_active_voices(const PL_PolySwap* s)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return 0;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_active_voices(a) : 0;
}

int pl_poly_swap_voice_note(const PL_PolySwap* s, int v)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return -1;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_voice_note(a, v) : -1;
}

int pl_poly_swap_voice_state(const PL_PolySwap* s, int v)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return PL_VOICE_IDLE;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_voice_state(a, v) : PL_VOICE_IDLE;
}

float pl_poly_swap_voice_factor(const PL_PolySwap* s, int v)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return 0.0f;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_voice_factor(a, v) : 0.0f;
}

float pl_poly_swap_voice_smoothed_factor(const PL_PolySwap* s, int v)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return 1.0f;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_voice_smoothed_factor(a, v) : 1.0f;
}

float pl_poly_swap_last_wet_rms(const PL_PolySwap* s)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return 0.0f;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_last_wet_rms(a) : 0.0f;
}

float pl_poly_swap_bb_harm_rms(const PL_PolySwap* s)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return 0.0f;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_bb_harm_rms(a) : 0.0f;
}

float pl_poly_swap_bb_perc_rms(const PL_PolySwap* s)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return 0.0f;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_bb_perc_rms(a) : 0.0f;
}

float pl_poly_swap_agc_gain(const PL_PolySwap* s)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return 1.0f;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_agc_gain(a) : 1.0f;
}

float pl_poly_swap_tb_env_peak(const PL_PolySwap* s)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return 0.0f;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_tb_env_peak(a) : 0.0f;
}

float pl_poly_swap_voice_burst_gain(const PL_PolySwap* s, int voice)
{
    PL_PolyEngine* a;
    if (s == NULL)
        return 1.0f;
    a = PL_POLY_ACTIVE_LOAD(s);
    return (a != NULL) ? pl_poly_engine_voice_burst_gain(a, voice) : 1.0f;
}

void pl_poly_swap_get_counters(const PL_PolySwap* s, PL_PolyVoiceCounters* out)
{
    PL_PolyEngine* a;
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (s == NULL)
        return;
    a = PL_POLY_ACTIVE_LOAD((PL_PolySwap*)s);
    if (a != NULL)
        pl_poly_engine_get_counters(a, out);
}

int pl_poly_swap_get_formant_diag(const PL_PolySwap* s, float* srcK,
                                  float* nnK, int maxK, float* factorOut)
{
    PL_PolyEngine* a;

    if (s == NULL)
        return 0;
    a = PL_POLY_ACTIVE_LOAD((PL_PolySwap*)s);
    return (a != NULL)
        ? pl_poly_engine_get_formant_diag(a, srcK, nnK, maxK, factorOut) : 0;
}

int pl_poly_swap_get_formant_src_diag(const PL_PolySwap* s, float* srcK,
                                      int maxK, float* factorOut,
                                      long long* timeOut, int* activeOut)
{
    PL_PolyEngine* a;

    if (s == NULL) {
        if (factorOut != NULL) *factorOut = 1.0f;
        if (timeOut != NULL) *timeOut = 0;
        if (activeOut != NULL) *activeOut = 0;
        return 0;
    }
    a = PL_POLY_ACTIVE_LOAD((PL_PolySwap*)s);
    if (a == NULL) {
        if (factorOut != NULL) *factorOut = 1.0f;
        if (timeOut != NULL) *timeOut = 0;
        if (activeOut != NULL) *activeOut = 0;
        return 0;
    }
    return pl_poly_engine_get_formant_src_diag(a, srcK, maxK, factorOut,
                                               timeOut, activeOut);
}

int pl_poly_swap_compute_formant_nn_diag(const PL_PolySwap* s,
                                         const float* srcK, int nSrcK,
                                         float factor, long long lpcTime,
                                         int lpcActive, float* nnK,
                                         int maxNnK)
{
    PL_PolyEngine* a;

    if (s == NULL)
        return 0;
    a = PL_POLY_ACTIVE_LOAD((PL_PolySwap*)s);
    return (a != NULL)
        ? pl_poly_engine_compute_formant_nn_diag(a, srcK, nSrcK, factor,
                                                 lpcTime, lpcActive, nnK,
                                                 maxNnK)
        : 0;
}
