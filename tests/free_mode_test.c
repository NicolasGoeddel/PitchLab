/*
 * PitchLab - FREE ueber den Poly-Motor (WP-46 Schritt 3)
 *
 * Prueft die drei verbindlichen Eigenschaften des neuen FREE-Pfads:
 *
 *   F1  Faktor-Exaktheit: FREE liefert exakt 2^(pitchSemitones/12),
 *       unabhaengig von a4 (432 / 440 / 480 Hz) und unabhaengig von der
 *       Tonhoehenerkennung. Gemessen wird der geglaettete Faktor der
 *       gehaltenen Stimme ueber die UI-Diagnose (uiEffectiveFactor), fuer
 *       mindestens drei Semitone-Werte je a4. Toleranz 1e-6 relativ.
 *   F2  Latenz: unveraendert PL_LATENCY_FRAME + aktive FFT, gemeldet aus der
 *       aktiven Konfiguration (hier FFT 1024 -> 1152 Samples).
 *   F3  Panik-Sicherheit: nach Panik-Anforderung UND All-Notes-Off klingt
 *       FREE weiter (RMS > 0), die Dauer-Haltenote wird neu gesetzt; keine
 *       haengenden Stimmen (genau eine aktive Stimme).
 *   F4  RT-Guard: begin_block()/process() ueber den FREE-Pfad (inklusive
 *       Panik/All-Notes-Off) allokieren und locken nicht.
 *   F5  Pegel im EINGESCHWUNGENEN Zustand fuer Faktor 1,0 und zwei weitere
 *       Faktoren (tests/support/pl_level_probe.h: Fensterbeginn aus Latenz +
 *       PL_WARMUP_MS + Glide + Sicherheitsabstand, Fenster >= 100 ms).
 *       NUR der Faktor-1,0-Wert ist eine Lautheitsaussage: bei Faktor != 1
 *       haengt der Pegel eines stationaeren Sinus an der Phase im Moment der
 *       Faktor-Aenderung und kann ueber Sekunden wandern (gemessen: -12
 *       Halbtoene 0.233 bei 129..279 ms, 0.136 bei 1429..1579 ms; +7
 *       Halbtoene 0.090 in beiden Fenstern). Diese Zahlen sind Diagnose.
 *   F6  FREE gegen MIDI_MONO bei Faktor 1,0 mit demselben Eingangssignal:
 *       erwartet wird ausschliesslich das Equal-Power-Pan des Poly-Pfads
 *       (1/sqrt(2) = -3,01 dB je Kanal). Ein groesserer Abstand waere ein
 *       echter Pegelsprung und wird berichtet, nicht korrigiert.
 *
 * Reines C11, kein JUCE. ctest `free_mode` (Label core).
 */

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"
#include "pl_voice_pool.h"   /* PL_WARMUP_MS (Einblendung des Poly-Motors) */
#include "pl_level_probe.h"  /* Pegelmessung im eingeschwungenen Zustand */

#define FM_SR        ( 48000 )
#define FM_BLOCK     ( 256 )
#define FM_FFT_IDX   ( 0 )        /* Choice-Index 0 = 1024 */
#define FM_FFT       ( 1024 )
#define FM_FIXED_REF ( 69 )       /* A4 als feste Referenznote */
#define FM_PI        ( 3.14159265358979323846 )
#define FM_N         ( 32768 )

/* Pegelmessung im eingeschwungenen Zustand: 1,0 s Puffer reichen fuer
 * Vorlauf (Latenz + Einblendung + Sicherheitsabstand) und ein 150-ms-Fenster
 * deutlich hinter der Einblendung. */
#define FM_LEVEL_N      ( 48000 )
#define FM_LEVEL_BLOCK  ( 256 )
#define FM_LEVEL_TONE   ( 440.0 )  /* A4: entspricht der festen Referenznote 69 */
#define FM_LEVEL_AMP    ( 0.5f )
#define FM_LEVEL_WIN_MS ( 150 )
#define FM_LEVEL_GUARD  ( 20.0f )

static int g_failures = 0;

static int report(const char* tag, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", tag,
           detail != NULL ? detail : "");
    if (!ok)
        g_failures++;
    return ok;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    /* Explicit Phase-Vocoder baseline for 128+FFT latency checks (F2). */
    b->value[PL_PARAM_ENGINE_MOTOR]   = 0.0f;
    b->value[PL_PARAM_FORMANT_MODE]   = 0.0f;
    b->value[PL_PARAM_FORMANT_MODEL]  = 0.0f;
    b->value[PL_PARAM_MAX_VOICES]     = 4.0f;
    b->value[PL_PARAM_VOICE_MIX]      = 0.0f;
    b->value[PL_PARAM_PITCH_DETECTOR] = 0.0f;
    b->value[PL_PARAM_PITCH_MIN_HZ]   = 25.0f;
    b->generation = 0;
}

/* FREE-Block: feste Referenznote, gewaehlter A4, gewaehlte Semitones,
 * 100 % Wet und keine Glide (Faktor steht sofort). */
static void free_block(PL_ParamBlock* b, float a4, float semis)
{
    block_defaults(b);
    b->value[PL_PARAM_PITCH_SOURCE]        = (float)PL_SRC_FREE;
    b->value[PL_PARAM_FFT_SIZE]            = (float)FM_FFT_IDX;
    b->value[PL_PARAM_OVERSAMPLING]        = 0.0f;      /* 4 */
    b->value[PL_PARAM_GLIDE_MS]            = 0.0f;      /* keine Glide */
    b->value[PL_PARAM_DRY_WET]             = 100.0f;
    b->value[PL_PARAM_A4]                  = a4;
    b->value[PL_PARAM_FIXED_REFERENCE_NOTE] = (float)FM_FIXED_REF;
    b->value[PL_PARAM_PITCH_SEMITONES]     = semis;
}

/* ------------------------------------------------------------------ */
/*              F1/F2: Faktor-Exaktheit und Latenz                     */
/* ------------------------------------------------------------------ */

static void test_factor_and_latency(void)
{
    static const float a4s[]   = { 432.0f, 440.0f, 480.0f };
    static const float semis[] = { -12.0f, 0.0f, 7.0f };
    static float in[FM_BLOCK];
    int ai, si;

    memset(in, 0, sizeof(in));

    for (ai = 0; ai < 3; ai++) {
        for (si = 0; si < 3; si++) {
            PL_ParamBlock b;
            PL_Instance* s;
            PL_UiState ui;
            PL_InstanceState st;
            double want, got, rel;
            int k;
            char buf[220];

            free_block(&b, a4s[ai], semis[si]);
            s = pl_instance_create();
            if (s == NULL) {
                report("F1", 0, "create() NULL");
                return;
            }
            if (pl_instance_prepare(s, FM_SR, FM_BLOCK, 1, 1, &b) != 0) {
                pl_instance_destroy(&s);
                report("F1", 0, "prepare() != 0");
                return;
            }

            /* Ein paar stille Bloecke: die Haltenote wird gesetzt und der
             * Faktor steht (Glide 0). Der Eingang ist still, der Faktor wird
             * trotzdem berechnet - gemessen wird die Stimme, nicht der Pegel. */
            for (k = 0; k < 8; k++) {
                const float* pin[1];
                float* pout[1];
                PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
                int no = 0;
                pin[0] = in;
                pout[0] = in;
                pl_instance_begin_block(s, &b);
                pl_instance_process(s, (const float* const*)pin, pout, 1, 1,
                                    FM_BLOCK, NULL, 0,
                                    oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
            }

            memset(&ui, 0, sizeof(ui));
            pl_instance_get_ui(s, &ui);
            got  = (double)ui.effectiveFactor;
            want = pow(2.0, (double)semis[si] / 12.0);
            rel  = fabs(got - want) / (want > 1.0 ? want : 1.0);

            snprintf(buf, sizeof(buf),
                     "a4=%.0f semis=%+.0f: Faktor %.9f (Soll %.9f, rel %.2e)",
                     a4s[ai], semis[si], got, want, rel);
            report("F1", rel <= 1e-6, buf);

            /* F2: Latenz = FRAME + aktive FFT, gemeldet aus der aktiven
             * Konfiguration. In FREE darf der Poly-Pfad nichts daran aendern. */
            memset(&st, 0, sizeof(st));
            pl_instance_state_get(s, &st);
            snprintf(buf, sizeof(buf),
                     "a4=%.0f: Latenz %d == %d + %d, activeFft=%d",
                     a4s[ai], pl_instance_latency(s), PL_LATENCY_FRAME,
                     st.activeFft, st.activeFft);
            report("F2",
                   pl_instance_latency(s) == (PL_LATENCY_FRAME + FM_FFT)
                       && st.activeFft == FM_FFT,
                   buf);

            pl_instance_destroy(&s);
        }
    }
}

/* ------------------------------------------------------------------ */
/*   F5/F6: Pegel im eingeschwungenen Zustand (WP-46 Messpruefung)     */
/* ------------------------------------------------------------------ */

/* MIDI_MONO-Block mit denselben Engine-Einstellungen wie der FREE-Block
 * (gleiche FFT/Oversampling/Glide/Dry-Wet). Seit WP-46 Schritt 4 laeuft auch
 * MIDI_MONO ueber den Poly-Motor; der Vergleich misst damit nicht mehr
 * "Codec gegen Poly", sondern dass beide Modi denselben Motor und dieselbe
 * Mischung benutzen. */
static void mono_block(PL_ParamBlock* b)
{
    block_defaults(b);
    b->value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_MONO;
    b->value[PL_PARAM_FFT_SIZE]     = (float)FM_FFT_IDX;
    b->value[PL_PARAM_OVERSAMPLING] = 0.0f;      /* 4 */
    b->value[PL_PARAM_GLIDE_MS]     = 0.0f;      /* kein Glide */
    b->value[PL_PARAM_DRY_WET]      = 100.0f;
    b->value[PL_PARAM_A4]           = 440.0f;
}

/* Ein Messdurchlauf ueber pl_level_render(): Stereo, 440-Hz-Sinus, Note 69.
 * FREE hat kein Note-On (Dauer-Haltenote ab Sample 0), MIDI_MONO beginnt die
 * Note bei Sample 0. Der Fensterbeginn kommt aus der gemeldeten Latenz +
 * PL_WARMUP_MS + Glide + Sicherheitsabstand; er wird NICHT geraten. */
static int probe_level(const PL_ParamBlock* b, int useNoteOn,
                       PL_LevelResult* out)
{
    PL_LevelRenderSpec spec;

    memset(&spec, 0, sizeof(spec));
    spec.sampleRate   = FM_SR;
    spec.blockSize    = FM_LEVEL_BLOCK;
    spec.totalSamples = FM_LEVEL_N;
    spec.nChannels    = 2;              /* Stereo: Panning wird sichtbar */
    spec.toneHz       = FM_LEVEL_TONE;
    spec.amplitude    = FM_LEVEL_AMP;
    spec.signalUntil  = -1;
    spec.noteOnAt     = useNoteOn ? 0 : -1;
    spec.noteOffAt    = -1;
    spec.note         = FM_FIXED_REF;
    spec.window.sampleRate  = FM_SR;
    spec.window.warmupMs    = PL_WARMUP_MS;
    spec.window.glideMs     = b->value[PL_PARAM_GLIDE_MS];
    spec.window.guardMs     = FM_LEVEL_GUARD;
    spec.window.windowMs    = FM_LEVEL_WIN_MS;
    spec.window.onsetSample = 0;

    return pl_level_render(b, &spec, out);
}

static void test_steady_level(void)
{
    static const float semis[] = { 0.0f, 7.0f, -12.0f };
    PL_LevelResult lv[3];
    PL_LevelResult mono;
    PL_ParamBlock b;
    const double panDb = 20.0 * log10(1.0 / sqrt(2.0));
    char buf[300];
    int i;

    for (i = 0; i < 3; i++) {
        free_block(&b, 440.0f, semis[i]);
        if (probe_level(&b, 0, &lv[i]) != 0) {
            report("F5", 0, "pl_level_render() fehlgeschlagen");
            return;
        }
        snprintf(buf, sizeof(buf),
                 "Faktor %.4f: RMS %.4f, Peak %.4f, Stereo-RMS %.4f, "
                 "Fenster %d..%d (%.0f..%.0f ms)",
                 pow(2.0, (double)semis[i] / 12.0),
                 lv[i].rms, lv[i].peak, lv[i].rmsStereo,
                 lv[i].windowStart, lv[i].windowEnd,
                 1000.0 * (double)lv[i].windowStart / (double)FM_SR,
                 1000.0 * (double)lv[i].windowEnd / (double)FM_SR);
        report("F5", lv[i].windowEnd > lv[i].windowStart
                         && lv[i].rms > 1.0e-3, buf);
    }

    /* F6: FREE gegen MIDI_MONO bei Faktor 1,0, gleicher Eingang (440 Hz,
     * 0,5). Beide Modi laufen seit WP-46 Schritt 4 ueber denselben
     * Poly-Motor; erwartet wird deshalb KEIN Pegelunterschied mehr (0 dB,
     * dieselbe Equal-Power-Pan-Verteilung). Der fruehere Codec-gegen-Poly-
     * Unterschied von -3,01 dB entfaellt, weil MIDI_MONO nicht mehr auf dem
     * Codec-Pfad liegt. Die Toleranz +/-1 dB deckt nur die Messstreuung des
     * eingeschwungenen Fensters ab. */
    mono_block(&b);
    if (probe_level(&b, 1, &mono) != 0) {
        report("F6", 0, "pl_level_render() (MIDI_MONO) fehlgeschlagen");
        return;
    }

    {
        const double dDb = 20.0 * log10((lv[0].rms + 1e-12)
                                        / (mono.rms + 1e-12));
        const double dStereo = 20.0 * log10((lv[0].rmsStereo + 1e-12)
                                            / (mono.rmsStereo + 1e-12));
        snprintf(buf, sizeof(buf),
                 "Faktor 1,0: FREE RMS %.4f (Peak %.4f) vs MIDI_MONO "
                 "%.4f (Peak %.4f) = %.2f dB (Poly-Pfad in beiden Modi, "
                 "erwartet 0,00 dB, Panning 1/sqrt(2) = %.2f dB)",
                 lv[0].rms, lv[0].peak, mono.rms, mono.peak, dDb, panDb);
        report("F6", dDb >= -1.0 && dDb <= 1.0, buf);
        printf("       Stereo-RMS: FREE %.4f, MIDI_MONO %.4f (%+.2f dB)\n",
               lv[0].rmsStereo, mono.rmsStereo, dStereo);
    }
}

/* ------------------------------------------------------------------ */
/*        F3/F4: Panik-Sicherheit und RT-Guard im FREE-Pfad            */
/* ------------------------------------------------------------------ */

static void test_panic_and_rt(void)
{
    static float in[FM_N];
    static float out[FM_N];
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    int pos, i, violations, mech;
    int panicAt = 16384;
    double sumsq = 0.0;
    double rms;
    char buf[260];

    /* 0.5-Sinus, damit der Wet-Anteil hoerbar ist. */
    for (i = 0; i < FM_N; i++) {
        in[i] = 0.5f * (float)sin(2.0 * FM_PI * 220.0 * (double)i
                                  / (double)FM_SR);
    }

    free_block(&b, 440.0f, 7.0f);
    s = pl_instance_create();
    if (s == NULL) {
        report("F3", 0, "create() NULL");
        return;
    }
    if (pl_instance_prepare(s, FM_SR, FM_BLOCK, 1, 1, &b) != 0) {
        pl_instance_destroy(&s);
        report("F3", 0, "prepare() != 0");
        return;
    }

    pl_rt_guard_reset();
    for (pos = 0; pos < FM_N; pos += FM_BLOCK) {
        const int len = (FM_N - pos < FM_BLOCK) ? (FM_N - pos) : FM_BLOCK;
        const float* pin[1];
        float* pout[1];
        PL_MidiInEvent ev = {0};

        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;
        int nev = 0;

        if (pos == panicAt) {
            /* Adapter-Panik (Transport-/Bypass-Flanke) UND ein
             * All-Notes-Off-Ereignis im selben Block. */
            memset(&ev, 0, sizeof(ev));
            ev.type = PL_MIDIIN_ALL_NOTES_OFF;
            ev.channel = 1;
            nev = 1;
            pl_instance_request_panic(s);
        }

        pin[0] = in + pos;
        pout[0] = out + pos;

        pl_rt_guard_enter("wp46 free mode block");
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, (const float* const*)pin, pout, 1, 1, len,
                            nev > 0 ? &ev : NULL, nev,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();
    }

    /* Messfenster: letzte 4096 Samples, sicher hinter Panik + Release. */
    for (i = FM_N - 4096; i < FM_N; i++)
        sumsq += (double)out[i] * (double)out[i];
    rms = sqrt(sumsq / 4096.0);

    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(s, &ui);

    snprintf(buf, sizeof(buf),
             "nach Panik+AllNotesOff: RMS %.6f (>1e-3), aktive Stimmen %d (==1), "
             "Stimmennote %d (==%d)",
             rms, ui.activeVoices, ui.voiceNote[0], FM_FIXED_REF);
    report("F3", rms > 1.0e-3 && ui.activeVoices == 1
                 && ui.voiceNote[0] == FM_FIXED_REF,
           buf);

    violations = pl_rt_guard_violation_count();
    mech = pl_rt_guard_mechanism_available();
    snprintf(buf, sizeof(buf),
             "FREE-Pfad inkl. Panik: %d Verstoss/Verstoesse, Mechanismus=%s (%d)",
             violations, pl_rt_guard_mechanism_name(), mech);
    report("F4", violations == 0, buf);

    pl_instance_destroy(&s);
}

int main(void)
{
    printf("PitchLab WP-46 Schritt 3 - FREE ueber den Poly-Motor\n");
    printf("SR %d Hz, Block %d, FFT %d, feste Referenznote MIDI %d\n\n",
           FM_SR, FM_BLOCK, FM_FFT, FM_FIXED_REF);
    test_factor_and_latency();
    test_steady_level();
    test_panic_and_rt();
    printf("\n%s (%d Fehler)\n",
           (g_failures == 0) ? "ALLE PASS" : "FEHLER", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
