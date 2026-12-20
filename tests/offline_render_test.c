/*
 * PitchLab - Deterministischer Offline-Render-Harness (WP-01, Teil B)
 *
 * Zweck: Eine reproduzierbare Vergleichsbasis fuer die heute vorhandene
 * Signalkette schaffen, OHNE den noch nicht existierenden pl_instance-Kern
 * (WP-30). Der Harness setzt deshalb direkt auf den vorhandenen C-Modulen auf
 * (Codec-Engine, Poly-Engine/Voice-Pool, Output-Gate, Bend) -
 * analog zu tests/ab_null_test.c und tests/regression_test.c.
 *
 * Deterministische Eingabe:
 *   - Eingangssignal aus xorshift32 mit festem Seed je Szenario (kein rand(),
 *     keine Zeit, keine Adressabhaengigkeit) plus deterministischem Ton-Anteil.
 *   - Das Signal wird pro Szenario EINMAL erzeugt und fuer alle Blockgroessen
 *     und beide Determinismus-Laeufe identisch wiederverwendet.
 *
 * Feste Blockgroessen: 1, 64, 512, 1024 (je eine eigene Render-Sequenz).
 *
 * Szenarien (je ein Satz Zweck):
 *   mono_unity   - Mono/FREE, Faktor 1.0: unveraenderter Codec-Basispfad.
 *   mono_seven   - Mono/FREE, +7 Halbtoene (Faktor 2^(7/12)): Band-Mapping,
 *                  Phasen- und Glaettungspfad der Mono-Engine.
 *   poly_midi    - Poly/MIDI mit Noten- und Bend-Events ueber mehrere Bloecke
 *                  (Offsets 0, 512, 1024, 1536, 1792, 2047): Voice-Pool,
 *                  Note->Faktor, Bend-Glaettung und Peak-Limiter.
 *   gate_only    - Gate aktiv mit Stille- und Note-Uebergaengen:
 *                  nur Output-Gate-Fade (die echte pl_mix-Dry/Wet-Kette
 *                  kommt erst in S5/WP-26 als mix_drywet).
 *
 * Laufzeitbudget: Signal-Laenge N = 2048 Samples (~42,7 ms @ 48 kHz) und
 * FFT = 1024/osamp = 4. Damit liegen die ersten 1152 Samples (Latenz
 * FRAME + FFT) noch in der Einschwingzeit; das ist bewusst so gewaehlt, um
 * die Zeilenzahl (Blockgroesse 1 erzeugt eine Zeile je Sample) und die
 * Golden-Datei klein zu halten. Die reduzierten N/FFT-Werte aendern nichts an
 * der Pruefschaerfe (Determinismus + Golden-Vergleich), sondern nur an der
 * Laenge des erfassten Ausschnitts.
 *
 * Messwerte je Block: RMS, Peak, Mittelwert, Bit-Hash ueber die Ausgabe.
 * Zwei Pruefebenen:
 *   1. Determinismus (immer, hart): jeder Lauf zweimal im selben Prozess,
 *      Bit-Hash-Vergleich ohne Toleranz.
 *   2. Golden-Vergleich: RMS/Peak/Mittelwert mit relativer Toleranz
 *      (PL_RENDER_REL_TOL), Hash exakt.
 *
 * Regenerierung: PL_UPDATE_BASELINES=1 ./pl_offline_render_test
 * (im ctest-Lauf ist die Variable nicht gesetzt).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

/* Sanitizer-Builds (-O1) vergleichen gegen die -O3-Golden nur ueber
 * RMS/Peak/Mean; der 2-Lauf-Bit-Determinismus bleibt immer aktiv. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#  define PL_IS_SANITIZER_BUILD 1
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#    define PL_IS_SANITIZER_BUILD 1
#  endif
#endif
#ifndef PL_IS_SANITIZER_BUILD
#  define PL_IS_SANITIZER_BUILD 0
#endif

#include "pitch_shifter_codec.h"
#include "pl_poly_engine.h"
#include "pl_bend.h"
#include "pl_output_gate.h"

/* ------------------------------------------------------------------ */
/*                      Feste Parameter des Harness                    */
/* ------------------------------------------------------------------ */

#define PL_RENDER_SR        ( 48000 )
#define PL_RENDER_FFT       ( 1024 )
#define PL_RENDER_OSAMP     ( 4 )
#define PL_RENDER_N         ( 2048 )   /* Samples je Szenario */
#define PL_RENDER_PI        ( 3.14159265358979323846 )

/* Basis-Seed der xorshift32-Quelle. Je Szenario wird ein fester, abgeleiteter
 * Seed verwendet (siehe k_scenarios), damit kein Szenario ein anderes
 * "zufaellig" beeinflusst. */
#define PL_RENDER_SEED_BASE ( 0x1BADB002u )

/* Version der Golden-Datei. Bei Format-/Semantikaenderung erhoehen.
 *
 * Version 2 (WP-25): Die Carrier-Stimme und der Parameter `carrierLevel`
 * wurden entfernt.
 *
 * Version 3 (WP-26/S5b): Das Szenario `gate_only` (nur Output-Gate-Huellkurve)
 * entfaellt und wird durch `mix_drywet` ersetzt: die ECHTE Kette aus
 * Poly-Engine + interner PL_Mix-Instanz mit Dry/Wet-Wechseln (0 -> 100 ->
 * 50 %) und Noten-Events. Damit laufen Dry-Ring, Wet-Gate und Limiter aus
 * pl_mix durch den Golden-Vergleich. `poly_midi` behaelt seine Events, wird
 * aber ebenfalls ueber PL_Mix gemischt (Gate aus dem Notenzustand). Die
 * betroffenen Szenarien (poly_midi, mix_drywet) liefern bewusst neue Werte;
 * mono_unity/mono_seven bleiben unveraendert. */
#define PL_BASELINE_FORMAT_VERSION ( 3 )

/* Pfad der Golden-Datei. Im CMake-Build absolut vorgegeben; der Fallback
 * dient nur einem manuellen Compile ausserhalb von CMake. */
#ifndef PL_OFFLINE_BASELINE
#define PL_OFFLINE_BASELINE "tests/baseline/offline_render.txt"
#endif

/* Relative Toleranz fuer den Golden-Vergleich der Pegelwerte.
 *
 * Existiert AUSSCHLIESSLICH fuer Compiler-/FPU-Unterschiede (z. B. FMA-
 * Kontraktion, abweichende libm-Rundung). Echte DSP-Abweichungen liegen um
 * Groessenordnungen darueber; die Toleranz darf NICHT dazu benutzt werden,
 * solche Abweichungen zu kaschieren. Der Hash wird IMMER exakt verglichen. */
#define PL_RENDER_REL_TOL   ( 1e-6 )

/* Absoluter Untergrund fuer Werte nahe 0 (insbesondere den Mittelwert).
 * Ohne ihn waere eine rein relative Toleranz bei mean ~ 0 unbrauchbar. */
#define PL_RENDER_ABS_FLOOR ( 1e-9 )

/* B5: Unter -O1/Sanitizer weichen die Pegel durch FMA-/Vektorisierungs-
 * unterschiede gegen die -O3-Golden ab (gemessen: max. relatives Delta
 * 1.8e-3 bei -84-dBFS-Bloecken, max. absolutes Delta 8.2e-7 auf 0.134).
 * Im Release-Build bleibt die strenge Toleranz und der exakte Hash aktiv. */
#if PL_IS_SANITIZER_BUILD
#  define PL_RENDER_REL_TOL_ACTIVE   ( 1e-5 )
#  define PL_RENDER_ABS_FLOOR_ACTIVE ( 1e-6 )
#else
#  define PL_RENDER_REL_TOL_ACTIVE   PL_RENDER_REL_TOL
#  define PL_RENDER_ABS_FLOOR_ACTIVE PL_RENDER_ABS_FLOOR
#endif

/* ------------------------------------------------------------------ */
/*                        Szenarien und Events                         */
/* ------------------------------------------------------------------ */

enum {
    EV_NOTE_ON = 1,
    EV_NOTE_OFF,
    EV_BEND,
    EV_GATE,
    EV_DRYWET
};

typedef struct {
    long offset;   /* Sample-Offset im Szenario-Signal */
    int  type;     /* EV_* */
    int  a;        /* Note / Bend14 / Gate-Open / dB*10 */
    int  b;        /* Velocity (nur NOTE_ON) */
} Ev;

typedef struct {
    const char* name;
    uint32_t    seed;
    double      freq;
    const Ev*   ev;
    int         nev;
} Scenario;

/* Poly/MIDI: Noten- und Bend-Events inklusive Offset 0 und letztem
 * Sample-Index (2047). Die Offsets liegen ueber mehrere Bloecke (z. B. bei
 * Blockgroesse 64 oder 512). */
static const Ev k_ev_poly[] = {
    {    0, EV_NOTE_ON,  69, 100 },
    {  512, EV_NOTE_ON,  72, 100 },
    { 1024, EV_BEND,  12288,   0 },
    { 1536, EV_NOTE_OFF, 69,   0 },
    { 1792, EV_BEND,   8192,   0 },
    { 2047, EV_NOTE_OFF, 72,   0 }
};

/* Dry/Wet: echte Kette (Poly-Engine + PL_Mix). dryWet 0 -> 100 -> 50 %,
 * waehrend Noten kommen und gehen. DryWet-Werte sind Prozent (0..100). */
static const Ev k_ev_mix[] = {
    {    0, EV_DRYWET,    0,   0 },   /* dryWet   0 % (nur Dry) */
    {    0, EV_NOTE_ON,  69, 100 },
    {  512, EV_DRYWET,  100,   0 },   /* dryWet 100 % (nur Wet) */
    { 1024, EV_NOTE_ON,  72, 100 },
    { 1280, EV_DRYWET,   50,   0 },   /* dryWet  50 % */
    { 1792, EV_NOTE_OFF, 69,   0 },
    { 2047, EV_NOTE_OFF, 72,   0 }
};

static const Scenario k_scenarios[] = {
    { "mono_unity",   PL_RENDER_SEED_BASE + 0u, 220.0, NULL,       0 },
    { "mono_seven",   PL_RENDER_SEED_BASE + 1u, 220.0, NULL,       0 },
    { "poly_midi",    PL_RENDER_SEED_BASE + 2u, 220.0, k_ev_poly,
      (int)(sizeof(k_ev_poly) / sizeof(k_ev_poly[0])) },
    { "mix_drywet",   PL_RENDER_SEED_BASE + 3u, 220.0, k_ev_mix,
      (int)(sizeof(k_ev_mix) / sizeof(k_ev_mix[0])) }
};

#define PL_RENDER_NSCEN ( (int)(sizeof(k_scenarios) / sizeof(k_scenarios[0])) )

/* Erfasste Bloecke je Szenario fuer alle Blockgroessen (alle teilen N). */
#define PL_RENDER_BLOCKSIZES { 1, 64, 512, 1024 }
#define PL_RENDER_NBLOCKSIZES ( 4 )

#define PL_RENDER_LINES_PER_SCEN ( PL_RENDER_N / 1 + PL_RENDER_N / 64 \
                                 + PL_RENDER_N / 512 + PL_RENDER_N / 1024 )
#define PL_RENDER_TOTAL_LINES ( PL_RENDER_NSCEN * PL_RENDER_LINES_PER_SCEN )

/* ------------------------------------------------------------------ */
/*                       Deterministisches Signal                      */
/* ------------------------------------------------------------------ */

static uint32_t render_xorshift32(uint32_t* s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

/* Baut das Szenario-Eingangssignal EINMAL. Deterministisch: nur Seed,
 * Sample-Index und die feste Tonfrequenz. */
static void render_build_input(float* buf, int n, uint32_t seed, double freq)
{
    uint32_t s = seed;
    int i;

    for (i = 0; i < n; i++) {
        const double t = (double)i;
        double tone = 0.35 * sin(2.0 * PL_RENDER_PI * freq * t / (double)PL_RENDER_SR)
                    + 0.18 * sin(2.0 * PL_RENDER_PI * (freq * 3.0) * t
                               / (double)PL_RENDER_SR);
        uint32_t x = render_xorshift32(&s);
        double noise = ((double)(x >> 8) / 8388608.0) - 1.0;
        buf[i] = (float)(tone + 0.08 * noise);
    }
}

/* ------------------------------------------------------------------ */
/*                         Render-Zustand                              */
/* ------------------------------------------------------------------ */

typedef struct {
    int              scenario;
    void*            codec;
    PL_PolyEngine*   poly;
    PL_Bend          bend;
    PL_OutputGate*   gate;
} RenderState;

/* Mono-Codec konfigurieren (FREE-Pfad, Faktor wie angegeben). */
static int render_init_codec(RenderState* st, float factor, int startOpen)
{
    st->codec = NULL;
    pitch_shifter_create(&st->codec);
    if (st->codec == NULL)
        return 0;

    pitch_shifter_init(st->codec, PL_RENDER_SR);
    pitch_shifter_setNumChannels(st->codec, 1);
    pitch_shifter_setFFTSizeOption(st->codec,
                                   PITCH_SHIFTER_FFTSIZE_1024);
    pitch_shifter_setOSampOption(st->codec,
                                 PITCH_SHIFTER_OSAMP_4);
    pitch_shifter_setSmoothingTimeMs(st->codec, 0.0f); /* keine Glide */
    pitch_shifter_setPitchShiftFactor(st->codec, factor);
    (void)pitch_shifter_initCodec(st->codec);

    st->gate = pl_output_gate_create();
    if (st->gate == NULL)
        return 0;
    pl_output_gate_prepare(st->gate, (double)PL_RENDER_SR);
    pl_output_gate_reset(st->gate, startOpen);
    return 1;
}

static int render_init(RenderState* st, int scenario)
{
    memset(st, 0, sizeof(*st));
    st->scenario = scenario;

    if (scenario == 0 || scenario == 1) {
        float factor = (scenario == 0)
                     ? 1.0f
                     : (float)pow(2.0, 7.0 / 12.0);
        return render_init_codec(st, factor, 1);
    }

    /* scenario == 2 (poly_midi) und scenario == 3 (mix_drywet): Poly-Engine mit
     * interner PL_Mix-Instanz (Dry/Wet/Gate/Limiter). */
    {
        PL_PolyEngine* e = pl_poly_engine_create();
        if (e == NULL)
            return 0;
        pl_poly_engine_set_fft_size(e, PL_RENDER_FFT, PL_RENDER_OSAMP);
        pl_poly_engine_prepare(e, (double)PL_RENDER_SR, 1, 1024);
        pl_poly_engine_set_max_voices(e, 4);
        pl_poly_engine_set_reference(e, PL_POLY_REF_FOLLOW_INPUT);
        pl_poly_engine_set_a4(e, 440.0f);
        pl_poly_engine_set_detected_f0(e, 220.0f, 1);
        st->poly = e;
        if (scenario == 2) {
            pl_poly_engine_set_dry_wet(e, 1.0f);
            pl_bend_init(&st->bend, (double)PL_RENDER_SR);
            pl_bend_set_range(&st->bend, 2);
        } else {
            /* mix_drywet startet trocken; Reset snappt die Wet-Glaettung. */
            pl_poly_engine_set_dry_wet(e, 0.0f);
            pl_poly_engine_reset(e);
        }
        return 1;
    }
}

static void render_free(RenderState* st)
{
    if (st->codec != NULL)
        pitch_shifter_destroy(&st->codec);
    if (st->poly != NULL)
        pl_poly_engine_destroy(&st->poly);
    if (st->gate != NULL)
        pl_output_gate_destroy(&st->gate);
}

static void render_event(RenderState* st, const Ev* ev)
{
    switch (ev->type) {
        case EV_NOTE_ON:
            if (st->poly != NULL)
                (void)pl_poly_engine_note_on(st->poly, ev->a, ev->b);
            break;
        case EV_NOTE_OFF:
            if (st->poly != NULL)
                pl_poly_engine_note_off(st->poly, ev->a);
            break;
        case EV_BEND:
            pl_bend_set_bend14(&st->bend, ev->a);
            break;
        case EV_GATE:
            if (st->gate != NULL)
                pl_output_gate_set_open(st->gate, ev->a);
            break;
        case EV_DRYWET:
            if (st->poly != NULL)
                pl_poly_engine_set_dry_wet(st->poly,
                                           (float)ev->a / 100.0f);
            break;
        default:
            break;
    }
}

/* Verarbeitet n Samples (n >= 1) aus in[] nach out[]. */
static void render_process(RenderState* st, const float* in, float* out, int n)
{
    const float* pin[1];
    float* pout[1];

    pin[0] = in;
    pout[0] = out;

    if (st->poly != NULL) {
        if (st->scenario == 2) {
            pl_bend_advance(&st->bend, n);
            pl_poly_engine_set_pitch_offset_semitones(st->poly,
                                                      pl_bend_get_semis(&st->bend));
        }
        /* Poly-Engine mischt Dry/Wet/Gate/Limiter ueber ihre PL_Mix-Instanz. */
        pl_poly_engine_process(st->poly, (const float* const*)pin, pout, 1, n);
        return;
    }

    pitch_shifter_process(st->codec, pin, pout, 1, 1, n);
}

/* ------------------------------------------------------------------ */
/*                       Messwerte je Block                            */
/* ------------------------------------------------------------------ */

typedef struct {
    double   rms;
    double   peak;
    double   mean;
    uint32_t hash;
} BlockMetric;

static uint32_t render_hash_sample(uint32_t h, float x)
{
    uint32_t bits;
    memcpy(&bits, &x, sizeof(bits));
    h ^= bits;
    h *= 16777619u;
    return h;
}

static BlockMetric render_block_metric(const float* x, int n)
{
    BlockMetric m;
    double sum = 0.0, sumsq = 0.0, peak = 0.0;
    uint32_t h = 2166136261u;   /* FNV-1a Offset-Basis */
    int i;

    for (i = 0; i < n; i++) {
        double v = (double)x[i];
        double a = fabs(v);
        sum += v;
        sumsq += v * v;
        if (a > peak)
            peak = a;
        h = render_hash_sample(h, x[i]);
    }

    m.rms  = (n > 0) ? sqrt(sumsq / (double)n) : 0.0;
    m.peak = peak;
    m.mean = (n > 0) ? (sum / (double)n) : 0.0;
    m.hash = h;
    return m;
}

/* Fuehrt einen kompletten Szenario-Lauf fuer EINE Blockgroesse aus und
 * schreibt die Messwerte je Block nach metrics[] (Rueckgabe: Blockanzahl). */
static int render_run(int scenario, const float* input, int blockSize,
                      BlockMetric* metrics, int maxBlocks)
{
    RenderState st;
    const Scenario* sc = &k_scenarios[scenario];
    float* out;
    long pos = 0;
    int bi = 0;

    if (!render_init(&st, scenario))
        return -1;

    out = (float*)calloc((size_t)PL_RENDER_N, sizeof(float));
    if (out == NULL) {
        render_free(&st);
        return -1;
    }

    while (pos < PL_RENDER_N && bi < maxBlocks) {
        long blockEnd = pos + blockSize;
        long segStart = pos;

        if (blockEnd > PL_RENDER_N)
            blockEnd = PL_RENDER_N;

        /* Block an Event-Offsets splitten -> sample-genaue Event-Injection. */
        while (segStart < blockEnd) {
            long next = blockEnd;
            int k;

            for (k = 0; k < sc->nev; k++)
                if (sc->ev[k].offset == segStart)
                    render_event(&st, &sc->ev[k]);

            for (k = 0; k < sc->nev; k++)
                if (sc->ev[k].offset > segStart && sc->ev[k].offset < next)
                    next = sc->ev[k].offset;

            render_process(&st, input + segStart, out + segStart,
                           (int)(next - segStart));
            segStart = next;
        }

        metrics[bi] = render_block_metric(out + pos, (int)(blockEnd - pos));
        bi++;
        pos = blockEnd;
    }

    render_free(&st);
    free(out);
    return bi;
}

/* ------------------------------------------------------------------ */
/*                    Golden-Datei (Schreiben/Lesen)                   */
/* ------------------------------------------------------------------ */

typedef struct {
    int      scenario;
    int      block;
    int      idx;
    double   rms;
    double   peak;
    double   mean;
    uint32_t hash;
} RenderLine;

static void render_format_line(char* buf, size_t cap, const RenderLine* ln)
{
    snprintf(buf, cap,
             "scenario=%s block=%d idx=%d rms=%.17g peak=%.17g mean=%.17g "
             "hash=%08x\n",
             k_scenarios[ln->scenario].name, ln->block, ln->idx,
             ln->rms, ln->peak, ln->mean, ln->hash);
}

static int render_write_baseline(const char* path,
                                 const RenderLine* lines, int count)
{
    FILE* f = fopen(path, "w");
    int i;

    if (f == NULL) {
        printf("[FAIL] offline_render Golden: kann nicht schreiben: %s\n", path);
        return 1;
    }

    fprintf(f, "# PitchLab Offline-Render-Golden (WP-01 Teil B)\n");
    fprintf(f, "# Formatversion: %d\n", PL_BASELINE_FORMAT_VERSION);
    fprintf(f, "# Erzeugt von tests/offline_render_test.c; SR=%d FFT=%d osamp=%d"
               " N=%d Seed=0x%08x\n",
            PL_RENDER_SR, PL_RENDER_FFT, PL_RENDER_OSAMP, PL_RENDER_N,
            PL_RENDER_SEED_BASE);
    fprintf(f, "# Regenerieren (explizit): PL_UPDATE_BASELINES=1 "
               "./pl_offline_render_test\n");
    fprintf(f, "# WP-88a (SIMD-Mathe atan2/sincos/log/exp): gegenueber WP-85b "
               "RMS/Peak gesamt < 3e-6 dB,\n");
    fprintf(f, "#   Worst-Block 0.023 dB bei ca. -88 dBFS (unhoerbar); "
               "Hashe neu gemessen.\n");
    fprintf(f, "# WP-88b (eigene SIMD-RFFT): gegenueber WP-88a RMS/Peak gesamt "
               "<= 2e-6 dB,\n");
    fprintf(f, "#   Worst-Block 0.066 dB bei ca. -84 dBFS (unhoerbar); "
               "Hashe neu gemessen.\n");
    fprintf(f, "# Format: eine Zeile je Szenario x Blockgroesse x Block:\n");
    fprintf(f, "#   scenario=<name> block=<n> idx=<i> rms=<double> "
               "peak=<double> mean=<double> hash=<8 hex>\n");
    fprintf(f, "# Szenarien:\n");
    fprintf(f, "#   mono_unity   - Mono/FREE, Faktor 1.0 (Codec-Basispfad)\n");
    fprintf(f, "#   mono_seven   - Mono/FREE, +7 Halbtoene (2^(7/12))\n");
    fprintf(f, "#   poly_midi    - Poly/MIDI, Noten- und Bend-Events (ueber PL_Mix)\n");
    fprintf(f, "#   mix_drywet   - Poly-Engine + PL_Mix, dryWet 0/100/50 mit Noten\n");
    fprintf(f, "#\n");
    fprintf(f, "# Bloecke: 1/64/512/1024. Die ersten Samples liegen wegen der\n");
    fprintf(f, "# Latenz (FRAME+FFT=1152) noch im Einschwingen; N=2048 haelt die\n");
    fprintf(f, "# Zeilenzahl fuer Blockgroesse 1 und die Laufzeit klein.\n");

    for (i = 0; i < count; i++) {
        char line[256];
        render_format_line(line, sizeof(line), &lines[i]);
        fputs(line, f);
    }

    if (fclose(f) != 0) {
        printf("[FAIL] offline_render Golden: fclose fehlgeschlagen: %s\n", path);
        return 1;
    }

    printf("[INFO] offline_render Golden neu geschrieben: %s (%d Zeilen)\n",
           path, count);
    return 0;
}

static int render_scenario_index(const char* name)
{
    int i;
    for (i = 0; i < PL_RENDER_NSCEN; i++)
        if (strcmp(name, k_scenarios[i].name) == 0)
            return i;
    return -1;
}

/* Liest die Golden-Datei; Rueckgabe: Zeilenanzahl oder -1 bei Fehler. */
static int render_load_baseline(const char* path, RenderLine* lines, int max)
{
    FILE* f = fopen(path, "r");
    char buf[256];
    int n = 0;

    if (f == NULL)
        return -1;

    while (fgets(buf, sizeof(buf), f) != NULL) {
        char name[64];
        int block, idx;
        double rms, peak, mean;
        unsigned int hash;

        if (buf[0] == '#' || buf[0] == '\n' || buf[0] == '\r')
            continue;
        if (sscanf(buf,
                   "scenario=%63s block=%d idx=%d rms=%lf peak=%lf mean=%lf "
                   "hash=%x",
                   name, &block, &idx, &rms, &peak, &mean, &hash) == 7) {
            if (n < max) {
                lines[n].scenario = render_scenario_index(name);
                lines[n].block = block;
                lines[n].idx = idx;
                lines[n].rms = rms;
                lines[n].peak = peak;
                lines[n].mean = mean;
                lines[n].hash = (uint32_t)hash;
                n++;
            }
        }
    }

    fclose(f);
    return n;
}

static int render_value_ok(double got, double exp)
{
    return fabs(got - exp)
        <= PL_RENDER_REL_TOL_ACTIVE * fabs(exp)
         + PL_RENDER_ABS_FLOOR_ACTIVE;
}

/* Vergleicht die im Lauf ermittelten Zeilen mit der Golden-Datei.
 * Rueckgabe: Anzahl Fehler. */
static int render_verify_baseline(const char* path,
                                  const RenderLine* got, int count)
{
    RenderLine* exp = (RenderLine*)calloc((size_t)count, sizeof(RenderLine));
    int n, i, fails = 0;

    if (exp == NULL) {
        printf("[FAIL] offline_render Golden: Speicher fuer Vergleich fehlt\n");
        return 1;
    }

    n = render_load_baseline(path, exp, count);
    if (n < 0) {
        printf("[FAIL] offline_render Golden: Datei nicht lesbar: %s "
               "(Regenerieren mit PL_UPDATE_BASELINES=1)\n", path);
        free(exp);
        return 1;
    }
    if (n != count) {
        printf("[FAIL] offline_render Golden: Zeilenzahl erwartet=%d "
               "gefunden=%d (%s)\n", count, n, path);
        free(exp);
        return 1;
    }

    for (i = 0; i < count; i++) {
        if (exp[i].scenario != got[i].scenario
            || exp[i].block != got[i].block
            || exp[i].idx != got[i].idx) {
            printf("[FAIL] offline_render Golden: Zeile %d Reihenfolge "
                   "erwartet=scenario=%d block=%d idx=%d "
                   "gefunden=scenario=%d block=%d idx=%d\n",
                   i, exp[i].scenario, exp[i].block, exp[i].idx,
                   got[i].scenario, got[i].block, got[i].idx);
            fails++;
            continue;
        }

#if !PL_IS_SANITIZER_BUILD
        if (exp[i].hash != got[i].hash) {
            printf("[FAIL] offline_render Golden: scenario=%s block=%d idx=%d "
                   "feld=hash erwartet=%08x gefunden=%08x\n",
                   k_scenarios[got[i].scenario].name, got[i].block, got[i].idx,
                   exp[i].hash, got[i].hash);
            fails++;
        }
#endif
        if (!render_value_ok(got[i].rms, exp[i].rms)) {
            printf("[FAIL] offline_render Golden: scenario=%s block=%d idx=%d "
                   "feld=rms erwartet=%.17g gefunden=%.17g\n",
                   k_scenarios[got[i].scenario].name, got[i].block, got[i].idx,
                   exp[i].rms, got[i].rms);
            fails++;
        }
        if (!render_value_ok(got[i].peak, exp[i].peak)) {
            printf("[FAIL] offline_render Golden: scenario=%s block=%d idx=%d "
                   "feld=peak erwartet=%.17g gefunden=%.17g\n",
                   k_scenarios[got[i].scenario].name, got[i].block, got[i].idx,
                   exp[i].peak, got[i].peak);
            fails++;
        }
        if (!render_value_ok(got[i].mean, exp[i].mean)) {
            printf("[FAIL] offline_render Golden: scenario=%s block=%d idx=%d "
                   "feld=mean erwartet=%.17g gefunden=%.17g\n",
                   k_scenarios[got[i].scenario].name, got[i].block, got[i].idx,
                   exp[i].mean, got[i].mean);
            fails++;
        }
    }

    free(exp);
    return fails;
}

/* ------------------------------------------------------------------ */
/*                              main                                  */
/* ------------------------------------------------------------------ */

static const char* render_baseline_path(void)
{
    const char* env = getenv("PL_OFFLINE_BASELINE");
    return (env != NULL && env[0] != '\0') ? env : PL_OFFLINE_BASELINE;
}

int main(void)
{
    static const int blocksizes[PL_RENDER_NBLOCKSIZES] = PL_RENDER_BLOCKSIZES;
    RenderLine* computed;
    float input[PL_RENDER_N];
    int total = 0;
    int fail = 0;
    int si, bi;
    const char* path;
    const char* upd;

    printf("PitchLab Offline-Render-Harness (SR=%d, FFT=%d, osamp=%d, N=%d)\n",
           PL_RENDER_SR, PL_RENDER_FFT, PL_RENDER_OSAMP, PL_RENDER_N);
    printf("Golden: %s\n", render_baseline_path());
    fflush(stdout);

    computed = (RenderLine*)calloc((size_t)PL_RENDER_TOTAL_LINES,
                                   sizeof(RenderLine));
    if (computed == NULL) {
        printf("[FAIL] offline_render: Speicher fuer Messzeilen fehlt\n");
        return 1;
    }

    for (si = 0; si < PL_RENDER_NSCEN; si++) {
        const Scenario* sc = &k_scenarios[si];

        /* Signal EINMAL je Szenario erzeugen und fuer alle Laeufe nutzen. */
        render_build_input(input, PL_RENDER_N, sc->seed, sc->freq);

        for (bi = 0; bi < PL_RENDER_NBLOCKSIZES; bi++) {
            const int bs = blocksizes[bi];
            const int nb = (PL_RENDER_N + bs - 1) / bs;
            BlockMetric* m1 = (BlockMetric*)calloc((size_t)nb, sizeof(BlockMetric));
            BlockMetric* m2 = (BlockMetric*)calloc((size_t)nb, sizeof(BlockMetric));
            int n1, n2, k;

            if (m1 == NULL || m2 == NULL) {
                printf("[FAIL] offline_render: Speicher fuer Blockmetriken fehlt\n");
                free(m1);
                free(m2);
                free(computed);
                return 1;
            }

            n1 = render_run(si, input, bs, m1, nb);
            n2 = render_run(si, input, bs, m2, nb);

            if (n1 != nb || n2 != nb) {
                printf("[FAIL] offline_render: scenario=%s block=%d "
                       "Blockanzahl erwartet=%d gefunden=%d/%d\n",
                       sc->name, bs, nb, n1, n2);
                fail++;
            } else {
                for (k = 0; k < nb; k++) {
                    if (m1[k].hash != m2[k].hash) {
                        printf("[FAIL] offline_render Determinismus: "
                               "scenario=%s block=%d idx=%d hash1=%08x "
                               "hash2=%08x\n",
                               sc->name, bs, k, m1[k].hash, m2[k].hash);
                        fail++;
                    } else {
                        RenderLine* ln = &computed[total++];
                        ln->scenario = si;
                        ln->block = bs;
                        ln->idx = k;
                        ln->rms = m1[k].rms;
                        ln->peak = m1[k].peak;
                        ln->mean = m1[k].mean;
                        ln->hash = m1[k].hash;
                    }
                }
            }

            free(m1);
            free(m2);
        }
    }

    if (fail == 0)
        printf("[PASS] offline_render Determinismus: %d Bloecke in %d Szenarien "
               "bit-identisch (2 Laeufe)\n", total, PL_RENDER_NSCEN);

    if (total != PL_RENDER_TOTAL_LINES) {
        printf("[FAIL] offline_render: erfasste Zeilen=%d erwartet=%d\n",
               total, PL_RENDER_TOTAL_LINES);
        fail++;
    }

    path = render_baseline_path();
    upd = getenv("PL_UPDATE_BASELINES");
    if (upd != NULL && strcmp(upd, "1") == 0) {
        if (render_write_baseline(path, computed, total) != 0)
            fail++;
    } else {
        int vf = render_verify_baseline(path, computed, total);
        if (vf != 0)
            fail += vf;
        else
            printf("[PASS] offline_render Golden: %d Zeilen wie %s\n",
                   total, path);
    }

    free(computed);

    printf("\n%s (%d Fehler)\n", (fail == 0) ? "ALLE PASS" : "FEHLER", fail);
    return (fail == 0) ? 0 : 1;
}
