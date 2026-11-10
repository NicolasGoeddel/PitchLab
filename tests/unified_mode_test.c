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
 *   D  der Dry-Anteil ist bei Dry/Wet = 0 % nicht stumm.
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
 * GEMESSENER IST-STAND VOR WP-46 (48 kHz, Block 256, Default-FFT 4096):
 *   Latenz      : 4224 Samples = 128 + 4096 in ALLEN vier Modi.
 *   Stimmen     : FREE/REFERENCE/MIDI_MONO 0 (kein Poly-Pool), MIDI_POLY 1
 *                 nach einer Note-On, 0 bei Stille.
 *   Wet-Gate    : Signal hoerbar (RMS 0.3530 / 0.3530 / 0.1377 / 0.0097),
 *                 Stille und nach Note-Off ~0. Der Poly-Wet-Anteil ist heute
 *                 deutlich leiser als der Mono-Wet-Anteil (eigene Normierung).
 *   Dry 0 %     : RMS 0.3530 in allen Modi (Dry nie stumm).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"

#define UM_SR      ( 48000 )
#define UM_BLOCK   ( 256 )
#define UM_N       ( 16384 )   /* 341 ms: Detektor sicher "voiced", Tail messbar */
#define UM_MAX     ( 32768 )
#define UM_PI      ( 3.14159265358979323846 )

/* Mess-Schwellen (nur Klassifikation "hoerbar/stumm", keine DSP-Schwelle).
 * Ist-Stand vor WP-46: der Wet-Anteil liegt bei ~0,3 RMS, Stille bei < 1e-4. */
#define UM_AUDIBLE ( 1.0e-3 )
#define UM_SILENT  ( 1.0e-4 )

static int g_failures = 0;
static long g_guard_viol = 0;

/* Puffer: je 32768 float (statisch, keine Allokation im Test-Pfad). */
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

/* Rendert eine Szene und liefert den RMS des Ausgangs im Fenster
 * [rmsFrom, rmsTo). `sigIn0`/`sigIn1` = 1 -> Sinus auf Eingang 1/2 bis
 * `sigUntil`, sonst Stille. `noteOnAt`/`noteOffAt` sind absolute Sample-Indizes
 * (<0 = kein Event; fuer FREE/REFERENCE ohne Wirkung). */
static double render(PL_Instance* s, const PL_ParamBlock* b,
                     int sigIn0, int sigIn1, int sigUntil,
                     int noteOnAt, int noteOffAt,
                     int n, int rmsFrom, int rmsTo)
{
    int nev = 0;
    int pos;
    int absEv[2];
    int nEv = 0;

    if (sigIn0)
        fill_sine(g_in0, n, sigUntil, 220.0, 0.5f);
    else
        memset(g_in0, 0, (size_t)n * sizeof(float));
    if (sigIn1)
        fill_sine(g_in1, n, sigUntil, 220.0, 0.5f);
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
        PL_MidiInEvent bev[4];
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
    double      rmsSig;      /* 100 % Wet, Signal                    */
    double      rmsSil;      /* 100 % Wet, Stille                    */
    double      rmsOff;      /* 100 % Wet, nach Note-Off             */
    double      rmsDry;      /* 0 % Wet -> Dry muss hoerbar sein     */
} ModeResult;

static void setup(PL_Instance* s, const PL_ParamBlock* b)
{
    pl_instance_release(s);
    pl_instance_prepare(s, UM_SR, UM_BLOCK, 2, 2, b);
}

/* Misst alle vier Kennzahlen fuer genau einen Modus. Jede Szene beginnt mit
 * einer frischen prepare(), damit kein Gate-/Stimmen-Zustand ueberlaeuft. */
static void run_mode(PL_Instance* s, ModeResult* r)
{
    PL_ParamBlock b;
    PL_UiState ui;
    PL_InstanceState st;
    const int tailFrom = (UM_N * 3) / 4;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)r->src;
    b.value[PL_PARAM_DRY_WET]      = 100.0f;

    /* L: Latenz und aktive FFT der frisch aktivierten Konfiguration. */
    setup(s, &b);
    r->latency = pl_instance_latency(s);
    memset(&st, 0, sizeof(st));
    pl_instance_state_get(s, &st);
    r->activeFft = st.activeFft;

    /* G/V: Stille. */
    setup(s, &b);
    r->rmsSil = render(s, &b, 0, 0, 0, -1, -1, UM_N, tailFrom, UM_N);
    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(s, &ui);
    r->voicesSil = ui.activeVoices;

    /* G/V: Signal. Note-On fuer die MIDI-Modi; in FREE/REFERENCE ohne Wirkung. */
    setup(s, &b);
    r->rmsSig = render(s, &b, 1, 1, UM_N, 0, -1, UM_N, tailFrom, UM_N);
    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(s, &ui);
    r->voicesSig = ui.activeVoices;

    /* G: nach Note-Off. Der Eingang wird bei 3/8 still, gemessen wird im
     * letzten Achtel - also sicher hinter "Signalende + gemeldete Latenz"
     * (4224 Samples). So enthaelt das Fenster weder das ausklingende Signal
     * noch den sehr leisen Fenster-Rest der Engine. */
    setup(s, &b);
    r->rmsOff = render(s, &b, 1, 1, (UM_N * 3) / 8, 0, (UM_N * 3) / 8, UM_N,
                       (UM_N * 7) / 8, UM_N);

    /* D: Dry/Wet = 0 % -> Dry bleibt hoerbar. */
    b.value[PL_PARAM_DRY_WET] = 0.0f;
    setup(s, &b);
    r->rmsDry = render(s, &b, 1, 1, UM_N, 0, -1, UM_N, tailFrom, UM_N);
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
    printf("PitchLab WP-46 Schritt 1 - Modus-Messbasis (Ist-Stand VOR dem Umbau)\n");
    printf("SR %d Hz, Block %d, N %d, Eingang Sinus 220 Hz / 0.5\n\n",
           UM_SR, UM_BLOCK, UM_N);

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
    }

    printf("%-11s %-8s %-7s %-8s %-8s %-8s %-8s %-6s %-6s\n",
           "Modus", "Latenz", "FFT", "RMS_Sig", "RMS_Sil", "RMS_Off",
           "RMS_Dry", "V_Sig", "V_Sil");
    for (i = 0; i < 4; ++i) {
        printf("%-11s %-8d %-7d %-8.4f %-8.5f %-8.5f %-8.4f %-6d %-6d\n",
               res[i].name, res[i].latency, res[i].activeFft,
               res[i].rmsSig, res[i].rmsSil, res[i].rmsOff, res[i].rmsDry,
               res[i].voicesSig, res[i].voicesSil);
    }
    printf("\n");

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

    /* V: Stimmenzahl. Ist-Stand vor WP-46:
     *   FREE/REFERENCE/MIDI_MONO -> kein Poly-Pool, uiActiveVoices bleibt 0.
     *   MIDI_POLY -> nach genau einer Note-On 1, bei Stille 0. */
    for (i = 0; i < 4; ++i) {
        const int isPoly = (res[i].src == PL_SRC_MIDI_POLY);
        const int expSig = isPoly ? 1 : 0;
        snprintf(detail, sizeof(detail),
                 "nach Note-On %d (erwartet %d), Stille %d (erwartet 0)",
                 res[i].voicesSig, expSig, res[i].voicesSil);
        report("V", res[i].name,
               res[i].voicesSig == expSig && res[i].voicesSil == 0, detail);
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

    /* RT-Guard: begin_block/process allokations- und lockfrei. */
    snprintf(detail, sizeof(detail), "Verstoesse insgesamt: %ld", g_guard_viol);
    report("RT", "ALLE", g_guard_viol == 0, detail);

    printf("\n%s (%d Fehler)\n",
           g_failures == 0 ? "ERGEBNIS: alle Pruefungen gruen"
                           : "ERGEBNIS: FEHLER",
           g_failures);
    return (g_failures == 0) ? 0 : 1;
}
