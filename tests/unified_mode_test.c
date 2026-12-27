/*
 * PitchLab - Messbasis fuer die Modus-Vereinheitlichung (WP-46, Schritt 1).
 *
 * REGRESSIONSCHUTZ, KEIN ZIEL: Dieser Test haelt den IST-ZUSTAND VOR WP-46
 * fuer alle vier Quellmodi fest (FREE, REFERENCE, MIDI_MONO, MIDI_POLY) und
 * dokumentiert damit, was heute tatsaechlich passiert:
 *   L  gemeldete Latenz (muss PL_LATENCY_FRAME + aktive FFT sein, in allen
 *      Modi gleich),
 *   V  Anzahl aktiver Stimmen (heute: FREE/REFERENCE/MIDI_MONO = 0, weil es
 *      dort keinen Poly-Pool gibt; MIDI_POLY = 1 nach genau einer Note-On),
 *   G  hoerbarer Wet-Anteil als Mass fuer das Wet-Gate (Stille / Signal /
 *      nach Note-Off),
 *   D  der Dry-Anteil ist bei Dry/Wet = 0 % nicht stumm,
 *   P  Pegel-Normalisierung von MIDI_MONO und MIDI_POLY (kein Teilen durch
 *      die maximale Stimmenzahl).
 *
 * WICHTIG: Die Erwartungen unten beschreiben den GEMESSENEN Ist-Stand vor dem
 * Umbau. Nach den Schritten 2..6 von WP-46 (Mono ueber die Poly-Engine) wird
 * dieser Test BEWUSST angepasst. Bis dahin darf er NICHT durch Code- oder
 * Schwellenaenderungen "gruen gemacht" werden (AGENTS: kein Threshold-Tuning).
 *
 * Reines C11, ohne JUCE/Host. RT-Guard (tests/support/pl_rt_guard.h) liegt um
 * begin_block()/process(), damit die Messung den heutigen allokationsfreien
 * Audio-Pfad mitprueft.
 *
 * ---------------------------------------------------------------------------
 * MESSKORREKTUR (WP-46, Messpruefung): Die frueher hier dokumentierten Werte
 * (MIDI_MONO 0.1377 / MIDI_POLY 0.0097, "Poly ~23 dB leiser") waren ein
 * Messartefakt, kein Normierungsunterschied der Engines. Zwei Gruende:
 *
 *  1. Das Messfenster lag im letzten Viertel eines nur 341-ms-Puffers. Zu dem
 *     Zeitpunkt war weder die 85-ms-Einblendung der Stimme noch die
 *     Faktor-Konvergenz abgeschlossen (Warmup 85 ms + Gruppenlaufzeit 4224
 *     Samples = 88 ms + Glide 80 ms; die Detektion meldet erst ab ~128 ms
 *     "voiced").
 *  2. Zusaetzlich begann die Note bei Sample 0, also GLEICHZEITIG mit dem
 *     Eingangssignal. Die Stimme startet dann mit Faktor 1.0 und wird mitten
 *     im klingenden Ton umgestimmt.
 *
 * Der zweite Punkt ist der eigentliche Stolperstein: Bei einem STATIONAEREN
 * Ton haengt der Ausgangspegel des Phasen-Vocoders an der Phasenlage im
 * Moment der Faktor-Aenderung und schwebt danach ueber Sekunden um bis zu
 * 25 dB (gemessen an einem 220-Hz-Sinus: MIDI_POLY 0.19 bei Note-On nach
 * eingeschwungener Detektion gegen 0.007 bei Note-On gleichzeitig mit dem
 * Signal; bei faktor 1.0 gibt es diesen Effekt nicht). Ein einzelner
 * stationaerer Sinus ist deshalb KEINE brauchbare Pegel-Sonde fuer den
 * gestimmten Wet-Anteil.
 *
 * Diese Messung bildet die Hoerprobe nach:
 *  - Eingang laeuft ab Sample 0, die Note beginnt bei UM_NOTE_ON (256 ms,
 *    Detektion eingeschwungen), Puffer 2,048 s, Messfenster letztes Viertel
 *    (1,536 s..2,048 s) - weit hinter Warmup, Latenz, Priming und Glide.
 *  - voiceMix = SUM_1_OVER_N und maxVoices = 8 (Bedingungen der Hoerprobe).
 *  - Fuer den Normierungs-Nachweis (P) laeuft zusaetzlich ein Ton auf der
 *    gespielten Note (C4 = 261,6256 Hz bei Note 60). Dann ist der Zielfaktor
 *    genau 1,0, der Vocoder arbeitet transparent, und der Pegel ist eine
 *    stabile, von der Phasenlage unabhaengige Groesse.
 *
 * GEMESSENER IST-STAND NACH WP-46 SCHRITT 5, EINGESCHWUNGEN GEMESSEN
 * (48 kHz, Block 256, Default-FFT 4096). FREE, REFERENCE und MIDI_MONO laufen
 * jetzt ueber den Poly-Motor (je EINE wirksame Stimme); REFERENCE traegt eine
 * Dauer-Haltenote, deren Faktor per Override direkt aus der Audio-Referenz
 * kommt, und sein Gate folgt "voiced". Damit ist kein Modus mehr auf dem
 * Mono-Codec; MIDI_POLY ist unveraendert. Die Pegel kommen aus
 * tests/support/pl_level_probe.h: Fensterbeginn = Note-On + gemeldete Latenz +
 * PL_WARMUP_MS (85 ms) + 4x Glide (80 ms) + 20 ms Sicherheitsabstand,
 * Fensterlaenge 150 ms. Das ist bei diesem Puffer 36912..44112 Samples
 * (769..919 ms), also weit hinter Einblendung, Priming und Faktor-Glide:
 *   Latenz      : 4224 Samples = 128 + 4096 in ALLEN vier Modi.
 *   Stimmen     : FREE und REFERENCE 1 (Dauer-Haltenote, auch bei Stille),
 *                 MIDI_MONO und MIDI_POLY 1 nach einer Note-On (MIDI_MONO hart
 *                 auf 1 begrenzt). Bei Stille: FREE und REFERENCE 1, die
 *                 uebrigen 0.
 *   Wet-Gate    : Signal hoerbar, Stille und nach Note-Off ~0 (REFERENCE
 *                 schliesst jetzt ueber "voiced", nicht mehr ueber den Codec).
 *   Faktor 1,0  : alle vier Modi 0.2505 (Peak 0.3536) = 0.3542 * 1/sqrt(2)
 *                 -> -3.01 dB gegenueber dem frueheren Codec-Pfad
 *                 (Equal-Power-Pan des Poly-Pfads). REFERENCE verliert damit
 *                 gegenueber Schritt 4 genau diese 3.01 dB; kein Teiler durch
 *                 maxVoices.
 *   Faktor ~1,19: MIDI_MONO und MIDI_POLY 0.1920 (phasenlageabhaengig, siehe
 *                 oben - kein Loudness-Mass). FREE und REFERENCE bleiben in
 *                 dieser Szene bei Faktor 1,0 (0.2500), weil FREE ohne
 *                 pitchSemitones und REFERENCE mit gleichem Signal auf beiden
 *                 Eingaengen laeuft.
 *   Dry 0 %     : RMS 0.3536 in allen Modi (Dry nie stumm).
 *
 * HINWEIS ZUR MESSKORREKTUR: Dieses Fenster lag schon vorher (1,536..2,048 s)
 * hinter der Einblendung; die Zahlen aendern sich durch die praezisere
 * Fensterbestimmung nur im Bereich von 0,02 dB (0.3536 -> 0.3542,
 * 0.2500 -> 0.2505). Die wirklich irrefuehrenden Pegel standen in
 * tests/instance_render_test.c: dort sind die Fenster 2048 Samples lang und
 * liegen bei den FREE-Szenarien komplett in der 85-ms-Einblendung; die
 * Golden-Werte dort bleiben unveraendert (siehe Kommentar in jener Datei).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"
#include "pl_voice_pool.h"   /* PL_WARMUP_MS (Einblendung des Poly-Motors) */
#include "pl_level_probe.h"  /* Pegelmessung im eingeschwungenen Zustand */

#define UM_SR      ( 48000 )
#define UM_BLOCK   ( 256 )
/* 2,048 s: lang genug, dass Einblendung (85 ms), Gruppenlaufzeit (88 ms),
 * Priming und Faktor-Glide sicher abgeschlossen sind, bevor das Messfenster
 * beginnt. */
#define UM_N       ( 98304 )
#define UM_MAX     ( 102400 )
#define UM_PI      ( 3.14159265358979323846 )

/* Note-On erst nach dem Einschwingen der Detektion (256 ms). Der erste
 * "voiced"-Frame liegt bei diesem Testsignal bei ~128 ms; bei Note-On ab
 * Sample 0 wuerde die Stimme mit Faktor 1.0 starten und mitten im Ton
 * umgestimmt (siehe Kopfkommentar). */
#define UM_NOTE_ON ( 12288 )

/* Messfenster: letztes Viertel (1,536 s..2,048 s) = eingeschwungener Zustand. */
#define UM_WIN_FROM ( (UM_N * 3) / 4 )

/* Bedingungen wie in der Hoerprobe des Nutzers. */
#define UM_MAX_VOICES  ( 8 )
#define UM_VOICE_MIX   ( 0 )   /* 0 = SUM_1_OVER_N (Choice-Index, s. pl_params.c) */

/* Testtoene. 220 Hz bei Note 60 ergibt Faktor 261,63/220 = 1,1892 (der
 * gestimmte Fall). C4 = 261,6256 Hz bei Note 60 ergibt Faktor 1,0 (der
 * neutrale Fall, stabile Pegel-Sonde). */
#define UM_TONE_PITCHED ( 220.0 )
#define UM_TONE_NEUTRAL ( 261.6255653005986 )

/* Mess-Schwellen (nur Klassifikation "hoerbar/stumm", keine DSP-Schwelle).
 * Ist-Stand vor WP-46: der Wet-Anteil liegt bei ~0,01..0,35 RMS, Stille
 * bei < 1e-4. */
#define UM_AUDIBLE ( 1.0e-3 )
#define UM_SILENT  ( 1.0e-4 )

/* Fenster fuer den Normierungs-Nachweis (P): Poly darf nur durch das
 * Equal-Power-Pan leiser sein (theoretisch -3,01 dB), NICHT durch die
 * Stimmenzahl. -6 dB .. 0 dB dokumentiert genau das. */
#define UM_POLY_MIN_DB ( -6.0 )
#define UM_POLY_MAX_DB ( 0.0 )

static int g_failures = 0;
static long g_guard_viol = 0;

/* Puffer: je 102400 float (statisch, keine Allokation im Test-Pfad). */
static float g_in0[UM_MAX], g_in1[UM_MAX];
static float g_out0[UM_MAX], g_out1[UM_MAX];
static PL_MidiInEvent g_evbuf[4];

static int report(const char* name, const char* mode, int ok, const char* detail)
{
    printf("  [%s] %-2s %-11s %s\n", ok ? "PASS" : "FAIL", name, mode, detail);
    if (!ok)
        g_failures++;
    return ok ? 0 : 1;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    /* Explicit Phase-Vocoder baseline for unified-mode 128+FFT latency checks. */
    b->value[PL_PARAM_ENGINE_MOTOR]   = 0.0f;
    b->value[PL_PARAM_FORMANT_MODE]   = 0.0f;
    b->value[PL_PARAM_FORMANT_MODEL]  = 0.0f;
    b->value[PL_PARAM_MAX_VOICES]     = 4.0f;
    b->value[PL_PARAM_VOICE_MIX]      = 0.0f;
    b->value[PL_PARAM_PITCH_DETECTOR] = 0.0f;
    b->value[PL_PARAM_PITCH_MIN_HZ]   = 25.0f;
    b->generation = 0;
}

/* Sinus bis `until`, danach Stille. */
static void fill_sine(float* dst, int n, int until, double freq, float amp)
{
    int i;
    for (i = 0; i < n; i++)
        dst[i] = (i < until)
                     ? amp * (float)sin(2.0 * UM_PI * freq * (double)i
                                        / (double)UM_SR)
                     : 0.0f;
}

static double rms_of(const float* a, int from, int to)
{
    double s = 0.0;
    int i;
    if (to > UM_MAX)
        to = UM_MAX;
    if (to <= from)
        return 0.0;
    for (i = from; i < to; i++)
        s += (double)a[i] * (double)a[i];
    return sqrt(s / (double)(to - from));
}

static void ev_init(PL_MidiInEvent* e, int type, int note, int vel)
{
    memset(e, 0, sizeof(*e));
    e->sampleOffset = 0;
    e->type  = type;
    e->channel = 1;
    e->note  = note;
    e->velocity = vel;
}

/* Fenster fuer die eingeschwungene Messung: Beginn aus gemeldeter Latenz +
 * PL_WARMUP_MS + 4x Glide + Sicherheitsabstand (20 ms), Laenge 150 ms. */
static void steady_window(PL_LevelWindowSpec* w, const PL_ParamBlock* b,
                          int latency, int onsetSample)
{
    memset(w, 0, sizeof(*w));
    w->sampleRate     = UM_SR;
    w->latencySamples = latency;
    w->warmupMs       = PL_WARMUP_MS;
    w->glideMs        = b->value[PL_PARAM_GLIDE_MS];
    w->guardMs        = 20.0f;
    w->windowMs       = 150;
    w->onsetSample    = onsetSample;
}

/* Rendert eine Szene und liefert den RMS des Ausgangs im Fenster
 * [rmsFrom, rmsTo). `sigIn0`/`sigIn1` = 1 -> Sinus (Frequenz `toneHz`) auf
 * Eingang 1/2 bis `sigUntil`, sonst Stille. `noteOnAt`/`noteOffAt` sind
 * absolute Sample-Indizes (<0 = kein Event; fuer FREE/REFERENCE ohne Wirkung).
 *
 * Ist `steady` != NULL, wird zusaetzlich der Pegel im EINGESCHWUNGENEN
 * Zustand gemessen (pl_level_measure_channels) und deren RMS zurueckgegeben;
 * [rmsFrom, rmsTo) dient dann nur noch als Fallback fuer die uebrigen
 * Kennzahlen (Stille, Note-Off, Dry). */
static double render(PL_Instance* s, const PL_ParamBlock* b,
                     int sigIn0, int sigIn1, double toneHz, int sigUntil,
                     int noteOnAt, int noteOffAt,
                     int n, int rmsFrom, int rmsTo,
                     PL_LevelResult* steady)
{
    int nev = 0;
    int pos;
    int absEv[2];
    int nEv = 0;

    if (sigIn0)
        fill_sine(g_in0, n, sigUntil, toneHz, 0.5f);
    else
        memset(g_in0, 0, (size_t)n * sizeof(float));
    if (sigIn1)
        fill_sine(g_in1, n, sigUntil, toneHz, 0.5f);
    else
        memset(g_in1, 0, (size_t)n * sizeof(float));

    if (noteOnAt >= 0 && noteOnAt < n) {
        ev_init(&g_evbuf[nev], PL_MIDIIN_NOTE_ON, 60, 100);
        absEv[nEv++] = noteOnAt;
        nev++;
    }
    if (noteOffAt >= 0 && noteOffAt < n) {
        ev_init(&g_evbuf[nev], PL_MIDIIN_NOTE_OFF, 60, 0);
        absEv[nEv++] = noteOffAt;
        nev++;
    }

    pl_rt_guard_reset();
    for (pos = 0; pos < n; pos += UM_BLOCK) {
        const float* in[2];
        float* out[2];
        PL_MidiInEvent bev[4] = {0};

        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int nbev = 0;
        int no = 0;
        int len = (n - pos < UM_BLOCK) ? (n - pos) : UM_BLOCK;
        int k;

        for (k = 0; k < nev; ++k) {
            if (absEv[k] >= pos && absEv[k] < pos + len) {
                bev[nbev] = g_evbuf[k];
                bev[nbev].sampleOffset = absEv[k] - pos;
                nbev++;
            }
        }

        in[0] = g_in0 + pos;
        in[1] = g_in1 + pos;
        out[0] = g_out0 + pos;
        out[1] = g_out1 + pos;

        pl_rt_guard_enter("wp46 unified_mode block");
        pl_instance_begin_block(s, b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            bev, nbev, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();
    }
    g_guard_viol += pl_rt_guard_violation_count();

    if (steady != NULL) {
        const float* chans[2];
        PL_LevelWindowSpec w;

        chans[0] = g_out0;
        chans[1] = g_out1;
        steady_window(&w, b, pl_instance_latency(s),
                      (noteOnAt > 0) ? noteOnAt : 0);
        pl_level_measure_channels(chans, 2, n, &w, steady);
        return steady->rms;
    }

    return rms_of(g_out0, rmsFrom, rmsTo);
}

/* ------------------------------------------------------------------ */
/*                         Messung je Modus                           */
/* ------------------------------------------------------------------ */

typedef struct {
    int         src;
    const char* name;
    int         latency;
    int         activeFft;
    int         voicesSig;   /* aktive Stimmen bei Signal/Note-On   */
    int         voicesSil;   /* aktive Stimmen bei Stille           */
    /* Pegel im EINGESCHWUNGENEN Zustand (pl_level_probe): Fenster aus
     * Latenz + PL_WARMUP_MS + 4x Glide + Sicherheitsabstand, >= 100 ms. */
    double      rmsSig;      /* 100 % Wet, gestimmter Ton (220 Hz)   */
    double      peakSig;
    double      rmsStereoSig;
    int         winSigFrom;
    int         winSigTo;
    double      rmsSil;      /* 100 % Wet, Stille (kurzes Fenster)   */
    double      rmsOff;      /* 100 % Wet, nach Note-Off             */
    double      rmsDry;      /* 0 % Wet -> Dry muss hoerbar sein     */
    double      rmsNorm;     /* 100 % Wet, Ton auf der Note (F=1,0)  */
    double      peakNorm;
    double      rmsStereoNorm;
} ModeResult;

static void setup(PL_Instance* s, const PL_ParamBlock* b)
{
    pl_instance_release(s);
    pl_instance_prepare(s, UM_SR, UM_BLOCK, 2, 2, b);
}

/* Misst alle Kennzahlen fuer genau einen Modus. Jede Szene beginnt mit einer
 * frischen prepare(), damit kein Gate-/Stimmen-Zustand ueberlaeuft. */
static void run_mode(PL_Instance* s, ModeResult* r)
{
    PL_ParamBlock b;
    PL_UiState ui;
    PL_InstanceState st;
    const int noteOffAt = (UM_N * 3) / 8;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)r->src;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;
    /* Bedingungen der Hoerprobe: SUM_1_OVER_N (Choice-Index 0) und 8 Stimmen.
     * Beide Werte sind bereits Default, werden hier aber EXPLIZIT gesetzt,
     * damit die Messung nicht unbemerkt von Default-Aenderungen abhaengt. */
    b.value[PL_PARAM_VOICE_MIX]    = (float)UM_VOICE_MIX;
    b.value[PL_PARAM_MAX_VOICES]   = (float)UM_MAX_VOICES;

    /* L: Latenz und aktive FFT der frisch aktivierten Konfiguration. */
    setup(s, &b);
    r->latency = pl_instance_latency(s);
    memset(&st, 0, sizeof(st));
    pl_instance_state_get(s, &st);
    r->activeFft = st.activeFft;

    /* G/V: Stille. (Kurzes Fenster am Pufferende; kein Pegel im
     * eingeschwungenen Zustand, sondern ein Stille-Nachweis.) */
    setup(s, &b);
    r->rmsSil = render(s, &b, 0, 0, UM_TONE_PITCHED, 0, -1, -1,
                       UM_N, UM_WIN_FROM, UM_N, NULL);
    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(s, &ui);
    r->voicesSil = ui.activeVoices;

    /* G/V: Signal. Der Eingang laeuft ab Sample 0; die Note beginnt erst bei
     * UM_NOTE_ON, wenn die Detektion eingeschwungen ist (siehe Kopf). Note-On
     * fuer die MIDI-Modi; in FREE/REFERENCE ohne Wirkung.
     *
     * Der Pegel wird JETZT im eingeschwungenen Zustand gemessen (Beginn aus
     * Latenz + PL_WARMUP_MS + 4x Glide + 20 ms, Fenster 150 ms). Das fruehere
     * Fenster (1,536..2,048 s) lag ebenfalls hinter der Einblendung; die
     * Zahlen aendern sich daher nur um ~0,02 dB (siehe Kopfkommentar). */
    {
        PL_LevelResult lv;
        setup(s, &b);
        r->rmsSig    = render(s, &b, 1, 1, UM_TONE_PITCHED, UM_N, UM_NOTE_ON,
                              -1, UM_N, UM_WIN_FROM, UM_N, &lv);
        r->peakSig      = lv.peak;
        r->rmsStereoSig = lv.rmsStereo;
        r->winSigFrom   = lv.windowStart;
        r->winSigTo     = lv.windowEnd;
    }
    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(s, &ui);
    r->voicesSig = ui.activeVoices;

    /* G: nach Note-Off. Der Eingang wird bei 3/8 still, gemessen wird im
     * letzten Achtel - also sicher hinter "Signalende + gemeldete Latenz"
     * (4224 Samples) und hinter dem 20-ms-Release. So enthaelt das Fenster
     * weder das ausklingende Signal noch den sehr leisen Fenster-Rest der
     * Engine. */
    setup(s, &b);
    r->rmsOff = render(s, &b, 1, 1, UM_TONE_PITCHED, noteOffAt,
                       UM_NOTE_ON, noteOffAt, UM_N, (UM_N * 7) / 8, UM_N,
                       NULL);

    /* D: Dry/Wet = 0 % -> Dry bleibt hoerbar. */
    b.value[PL_PARAM_DRY_WET] = 0.0f;
    setup(s, &b);
    r->rmsDry = render(s, &b, 1, 1, UM_TONE_PITCHED, UM_N, UM_NOTE_ON, -1,
                       UM_N, UM_WIN_FROM, UM_N, NULL);
    b.value[PL_PARAM_DRY_WET] = 100.0f;
}

/* P: Normalisierung. Ton genau auf der gespielten Note (C4 -> Faktor 1,0):
 * der Vocoder ist transparent, der Pegel ist stabil und phasenunabhaengig.
 * Ein Teilen durch maxVoices (8) waere hier -18 dB und sofort sichtbar.
 *
 * Bewusst eine FRISCHE Instanz: Die Engine startet damit schon auf Faktor
 * 1,0. Auf einer gebrauchten Instanz wuerde der Faktor beim Note-On von dem
 * der Vorszene (hier ~1,19) auf 1,0 wechseln; bei einem stationaeren Ton
 * erzeugt dieser Wechsel allein eine phasenabhaengige Daempfung und wuerde
 * den Normierungs-Nachweis verfaelschen (siehe Kopfkommentar). */
static void run_norm(ModeResult* r)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_LevelResult lv;

    if (s == NULL)
        return;
    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)r->src;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;
    b.value[PL_PARAM_VOICE_MIX]    = (float)UM_VOICE_MIX;
    b.value[PL_PARAM_MAX_VOICES]   = (float)UM_MAX_VOICES;
    setup(s, &b);
    r->rmsNorm = render(s, &b, 1, 1, UM_TONE_NEUTRAL, UM_N, UM_NOTE_ON, -1,
                        UM_N, UM_WIN_FROM, UM_N, &lv);
    r->peakNorm      = lv.peak;
    r->rmsStereoNorm = lv.rmsStereo;
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/*      M: drei gehaltene Noten -> genau EINE wirksame Stimme          */
/* ------------------------------------------------------------------ */

/* Rendert [from,to) blockweise aus den vorbereiteten g_in0/g_in1-Puffern.
 * Optional wird genau ein Note-On bei `noteOnAt` (`< 0` = keins) injiziert. */
static void render_span(PL_Instance* s, const PL_ParamBlock* b,
                        int from, int to, int noteOnAt, int note)
{
    int pos;
    for (pos = from; pos < to; pos += UM_BLOCK) {
        const int len = (to - pos < UM_BLOCK) ? (to - pos) : UM_BLOCK;
        const float* in[2];
        float* out[2];
        PL_MidiInEvent bev[1] = {0};

        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int nbev = 0, no = 0;

        if (noteOnAt >= pos && noteOnAt < pos + len) {
            ev_init(&bev[0], PL_MIDIIN_NOTE_ON, note, 100);
            bev[0].sampleOffset = noteOnAt - pos;
            nbev = 1;
        }
        in[0] = g_in0 + pos; in[1] = g_in1 + pos;
        out[0] = g_out0 + pos; out[1] = g_out1 + pos;
        pl_rt_guard_enter("wp46 span");
        pl_instance_begin_block(s, b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            nbev ? bev : NULL, nbev,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();
    }
}

/* M: MIDI_MONO ist "MIDI_POLY mit genau einer Stimme". Drei gehaltene Noten
 * (60/64/67) duerfen deshalb nur EINE klingende Stimme erzeugen; die
 * uebrigen Pool-Plaetze bleiben IDLE, der Ausgang bleibt finit. */
static void test_mono_single_voice(void)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_UiState ui;
    const int notes[3] = { 60, 64, 67 };
    const int at[3]    = { 0, 3072, 6144 };
    int pos, k, finite = 1, othersIdle = 1;

    if (s == NULL) {
        report("M", "MIDI_MONO", 0, "create() NULL");
        return;
    }
    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_MONO;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;
    b.value[PL_PARAM_MAX_VOICES]   = (float)UM_MAX_VOICES;   /* 8 gewuenscht */
    setup(s, &b);

    fill_sine(g_in0, UM_N, UM_N, UM_TONE_PITCHED, 0.5f);
    fill_sine(g_in1, UM_N, UM_N, UM_TONE_PITCHED, 0.5f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));

    pl_rt_guard_reset();
    for (pos = 0; pos < UM_N; pos += UM_BLOCK) {
        const int len = (UM_N - pos < UM_BLOCK) ? (UM_N - pos) : UM_BLOCK;
        const float* in[2];
        float* out[2];
        PL_MidiInEvent bev[3] = {0};

        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int nbev = 0, no = 0;

        for (k = 0; k < 3; ++k)
            if (at[k] >= pos && at[k] < pos + len) {
                ev_init(&bev[nbev], PL_MIDIIN_NOTE_ON, notes[k], 100);
                bev[nbev].sampleOffset = at[k] - pos;
                nbev++;
            }
        in[0] = g_in0 + pos; in[1] = g_in1 + pos;
        out[0] = g_out0 + pos; out[1] = g_out1 + pos;
        pl_rt_guard_enter("wp46 mono single voice");
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            nbev ? bev : NULL, nbev,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();
    }
    g_guard_viol += pl_rt_guard_violation_count();

    for (pos = 0; pos < UM_N; ++pos)
        if (!isfinite(g_out0[pos]) || !isfinite(g_out1[pos])) {
            finite = 0;
            break;
        }
    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(s, &ui);
    for (k = 1; k < PL_MAX_VOICES; ++k)
        if (ui.voiceState[k] != PL_VOICE_IDLE)
            othersIdle = 0;

    {
        char buf[240];
        snprintf(buf, sizeof(buf),
                 "3 gehaltene Noten (60/64/67), maxVoices=%d gewuenscht: "
                 "activeVoices=%d, Voice0-State=%d, weitere Stimmen idle=%d, "
                 "Ausgang finit=%d",
                 UM_MAX_VOICES, ui.activeVoices, ui.voiceState[0],
                 othersIdle, finite);
        report("M", "MIDI_MONO",
               ui.activeVoices == 1 && finite && othersIdle
                   && ui.voiceState[0] != PL_VOICE_IDLE, buf);
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/*   W: MIDI_MONO <-> MIDI_POLY ohne Motortausch (kein Rebuild/Priming) */
/* ------------------------------------------------------------------ */
static void test_no_motor_swap(void)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_InstanceState st0, st1, st2;
    PL_UiState ui;
    int lat0, lat1, lat2, pos, ok, finite = 1;
    double rmsMin = 1.0;

    if (s == NULL) {
        report("W", "MONO<->POLY", 0, "create() NULL");
        return;
    }
    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_MONO;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;
    b.value[PL_PARAM_MAX_VOICES]   = (float)UM_MAX_VOICES;
    setup(s, &b);
    lat0 = pl_instance_latency(s);

    fill_sine(g_in0, UM_N, UM_N, UM_TONE_NEUTRAL, 0.4f);
    fill_sine(g_in1, UM_N, UM_N, UM_TONE_NEUTRAL, 0.4f);
    memset(g_out0, 0, sizeof(g_out0));
    memset(g_out1, 0, sizeof(g_out1));

    pl_rt_guard_reset();
    /* 0..12288: MIDI_MONO mit einer gehaltenen Note (Note-On bei 0). */
    render_span(s, &b, 0, 12288, 0, 60);
    pl_instance_state_get(s, &st0);

    /* Umschalten auf MIDI_POLY - Parameter + Service wie im Host. */
    pl_instance_set_param(s, PL_PARAM_PITCH_SOURCE, (double)PL_SRC_MIDI_POLY);
    pl_instance_service(s);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    lat1 = pl_instance_latency(s);
    render_span(s, &b, 12288, 24576, -1, 60);
    pl_instance_state_get(s, &st1);

    /* Zurueck auf MIDI_MONO. */
    pl_instance_set_param(s, PL_PARAM_PITCH_SOURCE, (double)PL_SRC_MIDI_MONO);
    pl_instance_service(s);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_MONO;
    lat2 = pl_instance_latency(s);
    render_span(s, &b, 24576, UM_N, -1, 60);
    pl_instance_state_get(s, &st2);
    g_guard_viol += pl_rt_guard_violation_count();

    /* Kein Aussetzer: kleinster Block-RMS ab dem ersten Umschalten. */
    for (pos = 12288; pos < UM_N; pos += UM_BLOCK) {
        const int n = (UM_N - pos < UM_BLOCK) ? (UM_N - pos) : UM_BLOCK;
        double sum = 0.0;
        int i;
        for (i = 0; i < n; ++i) {
            const double v = 0.5 * ((double)g_out0[pos + i]
                                    + (double)g_out1[pos + i]);
            sum += v * v;
        }
        sum = sqrt(sum / (double)n);
        if (sum < rmsMin)
            rmsMin = sum;
    }
    for (pos = 0; pos < UM_N; ++pos)
        if (!isfinite(g_out0[pos]) || !isfinite(g_out1[pos])) {
            finite = 0;
            break;
        }
    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(s, &ui);

    ok = (lat1 == lat0) && (lat2 == lat0)
      && (st1.polyBuildCount == st0.polyBuildCount)
      && (st2.polyBuildCount == st0.polyBuildCount)
      && (rmsMin > 0.02) && finite && (ui.activeVoices == 1);

    {
        char buf[260];
        snprintf(buf, sizeof(buf),
                 "Latenz %d/%d/%d, Poly-Builds %d/%d/%d (kein Neubau), "
                 "min Block-RMS %.3f nach dem Wechsel, activeVoices=%d, "
                 "finit=%d",
                 lat0, lat1, lat2,
                 st0.polyBuildCount, st1.polyBuildCount, st2.polyBuildCount,
                 rmsMin, ui.activeVoices, finite);
        report("W", "MONO<->POLY", ok, buf);
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/*   T: WP-44 Transition — Moduswechsel ohne Klick und ohne Neubau    */
/* ------------------------------------------------------------------ */
/* WP-44 verlangt einen Klick-Nachweis unter definierter Schwelle und
 * konstante Latenz. Nach WP-46 gibt es keinen Motortausch mehr; geprueft wird
 * deshalb der vorhandene Wechsel (10-ms-Gate-Blende + Glide), nicht ein neuer
 * Crossfade. Alle geordneten Moduspaare (12) laufen auf einer frischen
 * Instanz: Vorlauf 1,536 s mit klingender Quelle, Wechsel, Nachlauf 512 ms.
 * Klick-Metrik wie tests/mix_test.c: max|out[i]-out[i-1]| / RMS(vor dem
 * Wechsel) < 0.5. Zusaetzlich: Latenz und Poly-Build-Zaehler unveraendert,
 * Ausgang finit, RT-Guard sauber. */
static void test_transition(void)
{
    static const int   srcs[4]  = { PL_SRC_FREE, PL_SRC_REFERENCE,
                                    PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY };
    static const char* names[4] = { "FREE", "REFERENCE",
                                    "MIDI_MONO", "MIDI_POLY" };
    const int block      = UM_BLOCK;
    const int preBlocks  = 288;             /* 73 728 Samples = 1,536 s */
    const int postBlocks = 96;              /* 24 576 Samples = 0,512 s */
    const int total      = (preBlocks + postBlocks) * block;
    const int switchPos  = preBlocks * block;
    double worst = 0.0;
    int worstA = -1, worstB = -1;
    int failures = 0;
    int a, b;

    for (a = 0; a < 4; ++a) {
        for (b = 0; b < 4; ++b) {
            PL_Instance* s;
            PL_ParamBlock pb;
            PL_InstanceState st0, st1;
            int lat0, lat1;
            double rmsBefore, maxDelta = 0.0, ratio;
            int finite = 1, i;
            const int midiFrom = (srcs[a] == PL_SRC_MIDI_MONO
                                  || srcs[a] == PL_SRC_MIDI_POLY);
            const int midiTo   = (srcs[b] == PL_SRC_MIDI_MONO
                                  || srcs[b] == PL_SRC_MIDI_POLY);

            if (a == b)
                continue;

            block_defaults(&pb);
            pb.value[PL_PARAM_PITCH_SOURCE] = (float)srcs[a];
            pb.value[PL_PARAM_DRY_WET]      = 100.0f;
            pb.value[PL_PARAM_GLIDE_MS]     = 80.0f;

            s = pl_instance_create();
            if (s == NULL) {
                report("T", "TRANS", 0, "create() NULL");
                return;
            }
            setup(s, &pb);
            lat0 = pl_instance_latency(s);
            pl_instance_state_get(s, &st0);

            fill_sine(g_in0, total, total, UM_TONE_PITCHED, 0.5f);
            fill_sine(g_in1, total, total, UM_TONE_PITCHED, 0.5f);
            memset(g_out0, 0, (size_t)total * sizeof(float));
            memset(g_out1, 0, (size_t)total * sizeof(float));

            pl_rt_guard_reset();
            for (i = 0; i < preBlocks + postBlocks; ++i) {
                const int pos = i * block;
                const float* in[2];
                float* out[2];
                PL_MidiInEvent ev = {0};

                PL_MidiInEvent* evp = NULL;
                PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
                int nev = 0, no = 0;

                if (i == preBlocks) {
                    /* Control-Pfad: Wunsch setzen und anwenden, danach den
                     * Block-Snapshot auf den Zielmodus stellen. */
                    pl_instance_set_param(s, PL_PARAM_PITCH_SOURCE,
                                          (double)srcs[b]);
                    pl_instance_service(s);
                    pb.value[PL_PARAM_PITCH_SOURCE] = (float)srcs[b];
                }
                if (midiFrom && UM_NOTE_ON >= pos
                    && UM_NOTE_ON < pos + block) {
                    /* Signal laeuft ab 0; Note erst nach dem Einschwingen der
                     * Detektion (wie in run_mode), damit die Quelle sicher
                     * eingeschwungen ist, bevor gewechselt wird. */
                    ev_init(&ev, PL_MIDIIN_NOTE_ON, 60, 100);
                    ev.sampleOffset = UM_NOTE_ON - pos;
                    evp = &ev; nev = 1;
                } else if (i == preBlocks && midiTo && !midiFrom) {
                    /* Quelle FREE/REFERENCE hat keine Note im Poly-Pool;
                     * damit der Zielmodus klingt, Note-On am Wechsel. */
                    ev_init(&ev, PL_MIDIIN_NOTE_ON, 60, 100);
                    ev.sampleOffset = 0;
                    evp = &ev; nev = 1;
                }

                in[0] = g_in0 + pos; in[1] = g_in1 + pos;
                out[0] = g_out0 + pos; out[1] = g_out1 + pos;
                pl_rt_guard_enter("wp44 transition");
                pl_instance_begin_block(s, &pb);
                pl_instance_process(s, (const float* const*)in, out, 2, 2,
                                    block, evp, nev, oev,
                                    PL_INSTANCE_MAX_OUT_EVENTS, &no);
                pl_rt_guard_exit();
            }
            g_guard_viol += pl_rt_guard_violation_count();

            pl_instance_state_get(s, &st1);
            lat1 = pl_instance_latency(s);

            for (i = 0; i < total; ++i)
                if (!isfinite(g_out0[i]) || !isfinite(g_out1[i])) {
                    finite = 0;
                    break;
                }

            rmsBefore = rms_of(g_out0, switchPos - 2048, switchPos);
            for (i = switchPos - 256; i < total; ++i) {
                const double d = fabs((double)g_out0[i]
                                      - (double)g_out0[i - 1]);
                if (d > maxDelta)
                    maxDelta = d;
            }
            ratio = (rmsBefore > 1e-12) ? (maxDelta / rmsBefore) : 0.0;

            if (ratio > worst) {
                worst = ratio;
                worstA = a;
                worstB = b;
            }

            {
                const int ok = finite
                    && (lat0 == lat1)
                    && (st0.polyBuildCount == st1.polyBuildCount)
                    && (ratio < 0.5);
                char buf[300];
                snprintf(buf, sizeof(buf),
                         "%s->%s: ratio=%.3f (<0.5), Latenz %d/%d, "
                         "Poly-Builds %d/%d, finit=%d",
                         names[a], names[b], ratio, lat0, lat1,
                         st0.polyBuildCount, st1.polyBuildCount, finite);
                failures += report("T", "TRANS", ok, buf);
            }
            pl_instance_destroy(&s);
        }
    }

    {
        char buf[240];
        snprintf(buf, sizeof(buf),
                 "12 Moduspaare: schlechtester Klick-Ratio %.3f (%s->%s), "
                 "RT-Verstoesse gesamt %ld",
                 worst,
                 (worstA >= 0) ? names[worstA] : "-",
                 (worstB >= 0) ? names[worstB] : "-",
                 g_guard_viol);
        report("T", "ALLE", failures == 0 && g_guard_viol == 0, buf);
    }
}

/* ------------------------------------------------------------------ */
/*                              main                                  */
/* ------------------------------------------------------------------ */

int main(void)
{
    const int   srcs[4]  = { PL_SRC_FREE, PL_SRC_REFERENCE,
                             PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY };
    const char* names[4] = { "FREE", "REFERENCE", "MIDI_MONO", "MIDI_POLY" };
    ModeResult res[4];
    char detail[220];
    int i;
    int latOk = 1;
    int expectedLatency;

    memset(res, 0, sizeof(res));
    printf("PitchLab WP-46 - Modus-Messbasis (Stand nach WP-46 Schritt 5, "
           "eingeschwungen gemessen)\n");
    printf("SR %d Hz, Block %d, N %d (%.3f s), Note-On bei %.1f ms\n",
           UM_SR, UM_BLOCK, UM_N, (double)UM_N / (double)UM_SR,
           1000.0 * (double)UM_NOTE_ON / (double)UM_SR);
    printf("Ton 1: %.1f Hz (Faktor ~1,19 fuer Note 60), Ton 2: %.1f Hz (Faktor 1,0); "
           "voiceMix=SUM_1_OVER_N, maxVoices=%d\n",
           UM_TONE_PITCHED, UM_TONE_NEUTRAL, UM_MAX_VOICES);
    printf("Pegel im eingeschwungenen Zustand: Fenster = Latenz + PL_WARMUP_MS "
           "(%.0f ms) + 4x Glide + 20 ms, Laenge 150 ms\n\n",
           (double)PL_WARMUP_MS);

    for (i = 0; i < 4; ++i) {
        PL_Instance* s = pl_instance_create();
        if (s == NULL) {
            printf("  [FAIL] create() fuer %s\n", names[i]);
            return 1;
        }
        res[i].src  = srcs[i];
        res[i].name = names[i];
        run_mode(s, &res[i]);
        pl_instance_destroy(&s);
        run_norm(&res[i]);
    }

    printf("%-11s %-7s %-5s %-8s %-8s %-8s %-8s %-8s %-8s %-8s %-6s %-6s\n",
           "Modus", "Latenz", "FFT", "RMS_Sig", "Peak_Sig", "RMS_Norm",
           "Peak_Norm", "RMS_Sil", "RMS_Off", "RMS_Dry", "V_Sig", "V_Sil");
    for (i = 0; i < 4; ++i) {
        printf("%-11s %-7d %-5d %-8.4f %-8.4f %-8.4f %-8.4f %-8.5f %-8.5f "
               "%-8.4f %-6d %-6d\n",
               res[i].name, res[i].latency, res[i].activeFft,
               res[i].rmsSig, res[i].peakSig, res[i].rmsNorm,
               res[i].peakNorm, res[i].rmsSil, res[i].rmsOff,
               res[i].rmsDry, res[i].voicesSig, res[i].voicesSil);
    }
    printf("Eingeschwungenes Fenster (Modus 0, L2 zeigt Gleichheit): "
           "%d..%d Samples = %.1f..%.1f ms\n\n",
           res[0].winSigFrom, res[0].winSigTo,
           1000.0 * (double)res[0].winSigFrom / (double)UM_SR,
           1000.0 * (double)res[0].winSigTo / (double)UM_SR);

    /* L1: Latenz == 128 + aktive FFT, in jedem Modus. */
    for (i = 0; i < 4; ++i) {
        expectedLatency = PL_LATENCY_FRAME + res[i].activeFft;
        snprintf(detail, sizeof(detail),
                 "Latenz %d == %d + %d", res[i].latency,
                 PL_LATENCY_FRAME, res[i].activeFft);
        latOk &= (report("L1", res[i].name,
                         res[i].latency == expectedLatency, detail) == 0);
    }
    /* L2: dieselbe Latenz in allen Modi. */
    for (i = 1; i < 4; ++i)
        latOk &= (res[i].latency == res[0].latency) ? 1 : 0;
    snprintf(detail, sizeof(detail),
             "gleiche Latenz in allen Modi: %d/%d/%d/%d", res[0].latency,
             res[1].latency, res[2].latency, res[3].latency);
    latOk &= (report("L2", "ALLE", latOk == 1, detail) == 0);

    /* V: Stimmenzahl. Stand nach WP-46 Schritt 5:
     *   FREE und REFERENCE -> je eine Dauer-Haltenote, deshalb 1 bei Signal
     *                UND bei Stille (REFERENCE: Gate bleibt bei Stille zu).
     *   MIDI_MONO -> Poly-Pfad mit wirksamer Grenze 1: nach Note-On 1,
     *                bei Stille 0.
     *   MIDI_POLY -> nach genau einer Note-On 1, bei Stille 0. */
    for (i = 0; i < 4; ++i) {
        const int isPoly = (res[i].src == PL_SRC_MIDI_POLY);
        const int isMono = (res[i].src == PL_SRC_MIDI_MONO);
        const int isFree = (res[i].src == PL_SRC_FREE);
        const int isRef  = (res[i].src == PL_SRC_REFERENCE);
        const int expSig = (isPoly || isFree || isMono || isRef) ? 1 : 0;
        const int expSil = (isFree || isRef) ? 1 : 0;
        snprintf(detail, sizeof(detail),
                 "nach Note-On %d (erwartet %d), Stille %d (erwartet %d)",
                 res[i].voicesSig, expSig, res[i].voicesSil, expSil);
        report("V", res[i].name,
               res[i].voicesSig == expSig && res[i].voicesSil == expSil,
               detail);
    }

    /* G: Wet-Gate. Hoerbarer Wet-Anteil bei Signal, stumm bei Stille und nach
     * Note-Off (FREE-Gate bleibt offen, hat bei Stille aber nichts zu passieren). */
    for (i = 0; i < 4; ++i) {
        snprintf(detail, sizeof(detail),
                 "Signal %.4f > %.4f, Stille %.5f < %.5f, nach Off %.5f < %.5f",
                 res[i].rmsSig, UM_AUDIBLE, res[i].rmsSil, UM_SILENT,
                 res[i].rmsOff, UM_SILENT);
        report("G", res[i].name,
               res[i].rmsSig > UM_AUDIBLE
                   && res[i].rmsSil < UM_SILENT
                   && res[i].rmsOff < UM_SILENT, detail);
    }

    /* D: Dry bei Dry/Wet = 0 % nicht stumm. */
    for (i = 0; i < 4; ++i) {
        snprintf(detail, sizeof(detail),
                 "Dry 0%%: RMS %.4f > %.4f", res[i].rmsDry, UM_AUDIBLE);
        report("D", res[i].name, res[i].rmsDry > UM_AUDIBLE, detail);
    }

    /* P: Pegel-Normalisierung MIDI_MONO vs. MIDI_POLY bei Faktor 1,0 (Ton auf
     * der gespielten Note). Stand nach WP-46 Schritt 4 laufen BEIDE Modi ueber
     * denselben Poly-Pfad; erwartet wird deshalb 0,00 dB Differenz (nur
     * Messstreuung). Der frueher gemessene -3,01-dB-Abstand war der
     * Codec-Pfad von MIDI_MONO und ist mit dem Wechsel entfallen. Ein Teiler
     * durch maxVoices waere -18 dB. */
    {
        const double mono = res[2].rmsNorm;
        const double poly = res[3].rmsNorm;
        const double dDb = 20.0 * log10((poly + 1e-12) / (mono + 1e-12));
        snprintf(detail, sizeof(detail),
                 "Faktor 1,0: MIDI_POLY %.4f vs MIDI_MONO %.4f = %.2f dB "
                 "(Poly-Pfad in beiden Modi, erwartet 0,00 dB; "
                 "Equal-Power-Pan je Kanal %.2f dB)",
                 poly, mono, dDb, 20.0 * log10(0.7071067811865476));
        report("P", "MONO/POLY", dDb >= -0.5 && dDb <= 0.5, detail);
    }

    /* M/W: Ein-Stimmen-Nachweis und Wechsel ohne Motortausch. */
    test_mono_single_voice();
    test_no_motor_swap();
    /* T: WP-44 Transition ueber alle geordneten Moduspaare. */
    test_transition();

    /* RT-Guard: begin_block/process allokations- und lockfrei. */
    snprintf(detail, sizeof(detail), "Verstoesse insgesamt: %ld", g_guard_viol);
    report("RT", "ALLE", g_guard_viol == 0, detail);

    printf("\n%s (%d Fehler)\n",
           g_failures == 0 ? "ERGEBNIS: alle Pruefungen gruen"
                           : "ERGEBNIS: FEHLER",
           g_failures);
    return (g_failures == 0) ? 0 : 1;
}
