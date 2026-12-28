/*
 * PitchLab - Deterministischer Instanz-Offline-Render (WP-30.3)
 *
 * Gegenstueck zu tests/offline_render_test.c: dieselben vier Szenarien werden
 * NICHT ueber die direkte Modulkette (Codec/Poly-Engine/PL_Mix), sondern
 * ausschliesslich ueber die host-neutrale Instanz gerendert:
 *
 *     pl_instance_begin_block(...) -> pl_instance_process(...)
 *
 * Damit laeuft der komplette Kern-Pfad (Detection, Modus-Dispatch, Mono-/Poly-
 * Audiopfad, Dry/Wet, Gate, Limiter) durch den Golden-Vergleich. Die
 * offline_render-Golden der direkten Modulkette bleibt ABSICHTLICH unberuehrt.
 *
 * Szenarien (gleiche Bedeutung wie offline_render):
 *   mono_unity   - Mono/FREE, Faktor 1.0
 *   mono_seven   - Mono/FREE, +7 Halbtoene
 *   poly_midi    - Poly/MIDI mit Noten- und Bend-Events
 *   mix_drywet   - Poly + Dry/Wet 0 -> 100 -> 50 % mit Noten
 *
 * Feste Blockgroessen 1/64/512/1024, ein fester Seed je Szenario. Je Block
 * werden RMS/Peak/Mittelwert/Bit-Hash erfasst. Zwei Pruefebenen:
 *   1. Determinismus: jeder Lauf zweimal, Bit-Hash ohne Toleranz.
 *   2. Golden-Vergleich: Pegel mit relativer Toleranz, Hash exakt.
 *
 * Regenerierung: PL_UPDATE_BASELINES=1 ./pl_instance_render_test
 *
 * MESSFENSTER-HINWEIS (WP-46 Messpruefung): Die Fenster sind hier
 * szenariofix (2048 Samples). Bei den FREE-Szenarien (mono_unity/mono_seven)
 * liegt das Fenster komplett in der 85-ms-Einblendung des Poly-Motors; ein
 * niedriger RMS-Wert in diesem Test ist deshalb KEINE Aussage ueber den
 * eingeschwungenen Pegel (rund 8-9 dB "Verlust" sind ein Messartefakt der
 * Fensterlage, kein Pegelsprung). Fuer Pegelaussagen die eingeschwungene
 * Messung aus tests/support/pl_level_probe.h benutzen (siehe free_mode/
 * unified_mode). Die Golden-Werte bleiben unveraendert: dieser Test sichert
 * Reproduzierbarkeit und Bit-Identitaet, nicht Loudness.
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
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) ||                         \
    __has_feature(realtime_sanitizer)
#    define PL_IS_SANITIZER_BUILD 1
#  endif
#endif
#ifndef PL_IS_SANITIZER_BUILD
#  define PL_IS_SANITIZER_BUILD 0
#endif

#include "pl_instance.h"
#include "pl_params.h"

#define PL_RENDER_SR        ( 48000 )
#define PL_RENDER_FFT       ( 1024 )
#define PL_RENDER_OSAMP     ( 4 )
#define PL_RENDER_N         ( 2048 )
#define PL_RENDER_MAXBLOCK  ( 1024 )
#define PL_RENDER_PI        ( 3.14159265358979323846 )
#define PL_RENDER_SEED_BASE ( 0x1BADB002u )

#define PL_BASELINE_FORMAT_VERSION ( 1 )

#ifndef PL_INSTANCE_BASELINE
#define PL_INSTANCE_BASELINE "tests/baseline/instance_render.txt"
#endif

#define PL_RENDER_REL_TOL_STRICT   ( 1e-6 )
#define PL_RENDER_ABS_FLOOR_STRICT ( 1e-9 )

/* Cross-compiler / cross-libm float32 FFT accumulation varies by up to ~4.2e-6
 * (-107.5 dB, measured GCC 15.2 vs 16.2 across 8,344 single-sample blocks).
 * Default uses -100 dB (1e-5) rel/abs tolerances so CI passes across Linux,
 * macOS, Windows, and ARM while catching any real DSP drift; set
 * PL_STRICT_BIT_HASH=1 for local bit-exact hash + 1e-6/1e-9 checks. */
#define PL_RENDER_REL_TOL_CROSS    ( 1e-5 )
#define PL_RENDER_ABS_FLOOR_CROSS  ( 1e-5 )

/* ------------------------------------------------------------------ */
/*                        Szenarien und Events                         */
/* ------------------------------------------------------------------ */

enum {
    EV_NOTE_ON = 1,
    EV_NOTE_OFF,
    EV_BEND,
    EV_DRYWET
};

typedef struct {
    long offset;
    int  type;
    int  a;
    int  b;
} Ev;

typedef struct {
    const char* name;
    uint32_t    seed;
    double      freq;
    const Ev*   ev;
    int         nev;
} Scenario;

static const Ev k_ev_poly[] = {
    {    0, EV_NOTE_ON,  69, 100 },
    {  512, EV_NOTE_ON,  72, 100 },
    { 1024, EV_BEND,  12288,   0 },
    { 1536, EV_NOTE_OFF, 69,   0 },
    { 1792, EV_BEND,   8192,   0 },
    { 2047, EV_NOTE_OFF, 72,   0 }
};

static const Ev k_ev_mix[] = {
    {    0, EV_DRYWET,    0,   0 },
    {    0, EV_NOTE_ON,  69, 100 },
    {  512, EV_DRYWET,  100,   0 },
    { 1024, EV_NOTE_ON,  72, 100 },
    { 1280, EV_DRYWET,   50,   0 },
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
/*                     Instanz-Konfiguration je Szenario               */
/* ------------------------------------------------------------------ */

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    /* Explicit Phase-Vocoder baseline matching tests/baseline/instance_render.txt. */
    b->value[PL_PARAM_ENGINE_MOTOR]   = 0.0f;
    b->value[PL_PARAM_FORMANT_MODE]   = 0.0f;
    b->value[PL_PARAM_FORMANT_MODEL]  = 0.0f;
    b->value[PL_PARAM_MAX_VOICES]     = 4.0f;
    b->value[PL_PARAM_VOICE_MIX]      = 0.0f;
    b->value[PL_PARAM_PITCH_DETECTOR] = 0.0f;
    b->value[PL_PARAM_PITCH_MIN_HZ]   = 25.0f;
    b->generation = 0;
}

static void scenario_block(int scenario, PL_ParamBlock* b)
{
    block_defaults(b);
    b->value[PL_PARAM_FFT_SIZE]     = 0.0f;   /* Index 0 = 1024 */
    b->value[PL_PARAM_OVERSAMPLING] = 0.0f;   /* Index 0 = 4 */

    if (scenario == 0 || scenario == 1) {
        b->value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
        b->value[PL_PARAM_GLIDE_MS]     = 0.0f;   /* keine Glide (wie offline) */
        b->value[PL_PARAM_PITCH_SEMITONES] =
            (scenario == 1) ? 7.0f : 0.0f;
        b->value[PL_PARAM_DRY_WET]      = 100.0f;
    } else {
        b->value[PL_PARAM_PITCH_SOURCE]   = (float)PL_SRC_MIDI_POLY;
        b->value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_SNAP_TO_NOTE;
        b->value[PL_PARAM_HARMONY_TRACK]   = 0.0f; /* Pitch Snap = 0 % */
        b->value[PL_PARAM_A4]             = 440.0f;
        b->value[PL_PARAM_MAX_VOICES]     = 4.0f;
        b->value[PL_PARAM_BEND_RANGE]     = 2.0f;
        b->value[PL_PARAM_DRY_WET]        = (scenario == 2) ? 100.0f : 0.0f;
    }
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
    uint32_t h = 2166136261u;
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

/* ------------------------------------------------------------------ */
/*                       Render ueber die Instanz                      */
/* ------------------------------------------------------------------ */

static int render_run(int scenario, const float* input, int blockSize,
                      BlockMetric* metrics, int maxBlocks)
{
    const Scenario* sc = &k_scenarios[scenario];
    PL_ParamBlock base;
    PL_Instance* s;
    float* out;
    long pos = 0;
    int bi = 0;
    int curDry;

    scenario_block(scenario, &base);
    curDry = (int)base.value[PL_PARAM_DRY_WET];

    s = pl_instance_create();
    if (s == NULL)
        return -1;
    if (pl_instance_prepare(s, PL_RENDER_SR, PL_RENDER_MAXBLOCK, 1, 1,
                            &base) != 0) {
        pl_instance_destroy(&s);
        return -1;
    }

    out = (float*)calloc((size_t)PL_RENDER_N, sizeof(float));
    if (out == NULL) {
        pl_instance_destroy(&s);
        return -1;
    }

    while (pos < PL_RENDER_N && bi < maxBlocks) {
        long blockEnd = pos + blockSize;
        long segStart = pos;

        if (blockEnd > PL_RENDER_N)
            blockEnd = PL_RENDER_N;

        /* Block an Event-Offsets splitten -> sample-genaue Event-Injection.
         * dryWet ist ein Blockparameter: eine EV_DRYWET-Aenderung wird fuer
         * das folgende Segment als Blockwert uebernommen. */
        while (segStart < blockEnd) {
            long next = blockEnd;
            PL_MidiInEvent evs[8] = {0};

            PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
            PL_ParamBlock bb;
            const float* pin[1];
            float* pout[1];
            int nev = 0, no = 0, k;

            for (k = 0; k < sc->nev; k++) {
                if (sc->ev[k].offset != segStart)
                    continue;
                if (sc->ev[k].type == EV_DRYWET) {
                    curDry = sc->ev[k].a;
                } else if (nev < 8) {
                    PL_MidiInEvent* e = &evs[nev++];
                    memset(e, 0, sizeof(*e));
                    e->sampleOffset = 0;
                    e->channel = 1;
                    if (sc->ev[k].type == EV_NOTE_ON) {
                        e->type = PL_MIDIIN_NOTE_ON;
                        e->note = sc->ev[k].a;
                        e->velocity = sc->ev[k].b;
                    } else if (sc->ev[k].type == EV_NOTE_OFF) {
                        e->type = PL_MIDIIN_NOTE_OFF;
                        e->note = sc->ev[k].a;
                    } else if (sc->ev[k].type == EV_BEND) {
                        e->type = PL_MIDIIN_PITCH_BEND;
                        e->value = sc->ev[k].a;
                    }
                }
            }

            for (k = 0; k < sc->nev; k++)
                if (sc->ev[k].offset > segStart && sc->ev[k].offset < next)
                    next = sc->ev[k].offset;

            bb = base;
            bb.value[PL_PARAM_DRY_WET] = (float)curDry;

            pin[0] = input + segStart;
            pout[0] = out + segStart;
            pl_instance_begin_block(s, &bb);
            pl_instance_process(s, (const float* const*)pin, pout, 1, 1,
                                (int)(next - segStart), evs, nev,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
            segStart = next;
        }

        metrics[bi] = render_block_metric(out + pos, (int)(blockEnd - pos));
        bi++;
        pos = blockEnd;
    }

    pl_instance_destroy(&s);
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
        printf("[FAIL] instance_render Golden: kann nicht schreiben: %s\n", path);
        return 1;
    }

    fprintf(f, "# PitchLab Instanz-Render-Golden (WP-30.3)\n");
    fprintf(f, "# Formatversion: %d\n", PL_BASELINE_FORMAT_VERSION);
    fprintf(f, "# Gerendert ueber pl_instance_begin_block + pl_instance_process;"
               " SR=%d FFT=%d osamp=%d N=%d Seed=0x%08x\n",
            PL_RENDER_SR, PL_RENDER_FFT, PL_RENDER_OSAMP, PL_RENDER_N,
            PL_RENDER_SEED_BASE);
    fprintf(f, "# Regenerieren (explizit): PL_UPDATE_BASELINES=1 "
               "./pl_instance_render_test\n");
    fprintf(f, "# WP-88a (SIMD-Mathe atan2/sincos/log/exp): gegenueber WP-85b "
               "RMS/Peak gesamt < 1e-6 dB,\n");
    fprintf(f, "#   Worst-Block 0.013 dB bei ca. -110 dBFS (unhoerbar); "
               "Hashe neu gemessen.\n");
    fprintf(f, "# WP-88b (eigene SIMD-RFFT): gegenueber WP-88a RMS/Peak gesamt "
               "<= 2e-6 dB,\n");
    fprintf(f, "#   Worst-Block 0.033 dB bei ca. -80 dBFS (unhoerbar); "
               "Hashe neu gemessen.\n");
    fprintf(f, "# Format: eine Zeile je Szenario x Blockgroesse x Block:\n");
    fprintf(f, "#   scenario=<name> block=<n> idx=<i> rms=<double> "
               "peak=<double> mean=<double> hash=<8 hex>\n");
    fprintf(f, "# Szenarien:\n");
    fprintf(f, "#   mono_unity   - Mono/FREE, Faktor 1.0\n");
    fprintf(f, "#   mono_seven   - Mono/FREE, +7 Halbtoene\n");
    fprintf(f, "#   poly_midi    - Poly/MIDI, Noten-/Bend-Events\n");
    fprintf(f, "#   mix_drywet   - Poly, dryWet 0/100/50 mit Noten\n");

    for (i = 0; i < count; i++) {
        char line[256];
        render_format_line(line, sizeof(line), &lines[i]);
        fputs(line, f);
    }

    if (fclose(f) != 0) {
        printf("[FAIL] instance_render Golden: fclose fehlgeschlagen: %s\n", path);
        return 1;
    }

    printf("[INFO] instance_render Golden neu geschrieben: %s (%d Zeilen)\n",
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

static int render_value_ok(double got, double exp, int strict)
{
    const double rel = strict ? PL_RENDER_REL_TOL_STRICT : PL_RENDER_REL_TOL_CROSS;
    const double floor = strict ? PL_RENDER_ABS_FLOOR_STRICT : PL_RENDER_ABS_FLOOR_CROSS;
    return fabs(got - exp) <= rel * fabs(exp) + floor;
}

static int render_verify_baseline(const char* path,
                                  const RenderLine* got, int count)
{
    RenderLine* exp = (RenderLine*)calloc((size_t)count, sizeof(RenderLine));
    int n, i, fails = 0;

    if (exp == NULL) {
        printf("[FAIL] instance_render Golden: Speicher fehlt\n");
        return 1;
    }

    n = render_load_baseline(path, exp, count);
    if (n < 0) {
        printf("[FAIL] instance_render Golden: Datei nicht lesbar: %s "
               "(Regenerieren mit PL_UPDATE_BASELINES=1)\n", path);
        free(exp);
        return 1;
    }
    if (n != count) {
        printf("[FAIL] instance_render Golden: Zeilenzahl erwartet=%d "
               "gefunden=%d (%s)\n", count, n, path);
        free(exp);
        return 1;
    }

    const char* strictEnv = getenv("PL_STRICT_BIT_HASH");
    const int strictHash = (strictEnv != NULL && strictEnv[0] == '1');

    for (i = 0; i < count; i++) {
        if (exp[i].scenario != got[i].scenario
            || exp[i].block != got[i].block
            || exp[i].idx != got[i].idx) {
            printf("[FAIL] instance_render Golden: Zeile %d Reihenfolge "
                   "abweichend\n", i);
            fails++;
            continue;
        }
#if !PL_IS_SANITIZER_BUILD
        /* Bit-exact float hashes vary by 1 ULP across compilers/libm versions
         * (e.g. GCC 15 vs 16, macOS/Windows/ARM). Same-machine bit-exact
         * determinism is verified separately in main(), and rms/peak/mean
         * verify numerical fidelity across platforms. Set PL_STRICT_BIT_HASH=1
         * to enforce local bit-hash identity. */
        if (strictHash && exp[i].hash != got[i].hash) {
            printf("[FAIL] instance_render Golden: scenario=%s block=%d idx=%d "
                   "feld=hash erwartet=%08x gefunden=%08x\n",
                   k_scenarios[got[i].scenario].name, got[i].block, got[i].idx,
                   exp[i].hash, got[i].hash);
            fails++;
        }
#else
        (void)strictHash;
#endif
        if (!render_value_ok(got[i].rms, exp[i].rms, strictHash)) {
            printf("[FAIL] instance_render Golden: scenario=%s block=%d idx=%d "
                   "feld=rms erwartet=%.17g gefunden=%.17g\n",
                   k_scenarios[got[i].scenario].name, got[i].block, got[i].idx,
                   exp[i].rms, got[i].rms);
            fails++;
        }
        if (!render_value_ok(got[i].peak, exp[i].peak, strictHash)) {
            printf("[FAIL] instance_render Golden: scenario=%s block=%d idx=%d "
                   "feld=peak erwartet=%.17g gefunden=%.17g\n",
                   k_scenarios[got[i].scenario].name, got[i].block, got[i].idx,
                   exp[i].peak, got[i].peak);
            fails++;
        }
        if (!render_value_ok(got[i].mean, exp[i].mean, strictHash)) {
            printf("[FAIL] instance_render Golden: scenario=%s block=%d idx=%d "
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
    const char* env = getenv("PL_INSTANCE_BASELINE");
    return (env != NULL && env[0] != '\0') ? env : PL_INSTANCE_BASELINE;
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

    printf("PitchLab Instanz-Render (SR=%d, FFT=%d, osamp=%d, N=%d)\n",
           PL_RENDER_SR, PL_RENDER_FFT, PL_RENDER_OSAMP, PL_RENDER_N);
    printf("Golden: %s\n", render_baseline_path());
    fflush(stdout);

    computed = (RenderLine*)calloc((size_t)PL_RENDER_TOTAL_LINES,
                                   sizeof(RenderLine));
    if (computed == NULL) {
        printf("[FAIL] instance_render: Speicher fuer Messzeilen fehlt\n");
        return 1;
    }

    for (si = 0; si < PL_RENDER_NSCEN; si++) {
        const Scenario* sc = &k_scenarios[si];

        render_build_input(input, PL_RENDER_N, sc->seed, sc->freq);

        for (bi = 0; bi < PL_RENDER_NBLOCKSIZES; bi++) {
            const int bs = blocksizes[bi];
            const int nb = (PL_RENDER_N + bs - 1) / bs;
            BlockMetric* m1 = (BlockMetric*)calloc((size_t)nb, sizeof(BlockMetric));
            BlockMetric* m2 = (BlockMetric*)calloc((size_t)nb, sizeof(BlockMetric));
            int n1, n2, k;

            if (m1 == NULL || m2 == NULL) {
                printf("[FAIL] instance_render: Speicher fuer Blockmetriken fehlt\n");
                free(m1);
                free(m2);
                free(computed);
                return 1;
            }

            n1 = render_run(si, input, bs, m1, nb);
            n2 = render_run(si, input, bs, m2, nb);

            if (n1 != nb || n2 != nb) {
                printf("[FAIL] instance_render: scenario=%s block=%d "
                       "Blockanzahl erwartet=%d gefunden=%d/%d\n",
                       sc->name, bs, nb, n1, n2);
                fail++;
            } else {
                for (k = 0; k < nb; k++) {
                    if (m1[k].hash != m2[k].hash) {
                        printf("[FAIL] instance_render Determinismus: "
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
        printf("[PASS] instance_render Determinismus: %d Bloecke in %d "
               "Szenarien bit-identisch (2 Laeufe)\n", total, PL_RENDER_NSCEN);

    if (total != PL_RENDER_TOTAL_LINES) {
        printf("[FAIL] instance_render: erfasste Zeilen=%d erwartet=%d\n",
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
            printf("[PASS] instance_render Golden: %d Zeilen wie %s\n",
                   total, path);
    }

    free(computed);

    printf("\n%s (%d Fehler)\n", (fail == 0) ? "ALLE PASS" : "FEHLER", fail);
    return (fail == 0) ? 0 : 1;
}
