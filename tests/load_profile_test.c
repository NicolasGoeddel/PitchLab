/*
 * PitchLab - Lastprofil und Belastungsszenarien (WP-02)
 *
 * Simulierter Audio-Thread: Die Verarbeitung laeuft in einem EIGENEN Thread
 * (pthread), der Block fuer Block treibt. Genutzt werden die produktiven
 * C-Module (Poly-Engine/Voice-Pool, Bend, MIDI-Out, MIDI-Latenzring).
 *
 * RT-Guard: Jeder Block wird in eine geschuetzte Region
 * (pl_rt_guard_enter/exit) gelegt. Allokation/Freigabe innerhalb dieser Region
 * ist ein HARTES FAIL. Der Trap-Mechanismus ist in
 * tests/support/pl_rt_guard.{h,c} dokumentiert (GNU ld --wrap auf dieser
 * Plattform).
 *
 * Szenarien (alle deterministisch, fester Seed):
 *   1. Blockgroessenmatrix 1/64/512/1024 auf dem Poly-Engine-Pfad.
 *   2. Konfigurationswechsel im laufenden Betrieb: FFT-/Oversampling-Wechsel
 *      und Kanalwechsel ueber pl_poly_engine_prepare (jeweils ausserhalb der
 *      geschuetzten Region auf dem Message-Thread).
 *   3. Noten-/Bend-Sturm ueber Poly-Engine + Bend + MIDI-Module, mit Events an
 *      Offset 0 und am letzten Sample-Index eines Blocks.
 *   4. Ueberlast/Absurdwerte: erzwungene Zusatzlast, Stille, DC, Inf/NaN.
 *      Die Ausgabe muss finit bleiben; danach muss sich der Zustand ohne
 *      Re-Init erholen (Normal-Signal liefert wieder Ausgabe).
 *
 * Messung: Wanduhrzeit pro Block (CLOCK_MONOTONIC) gegen das Blockbudget
 * blockSize / sampleRate. Berichtet werden Mittel, p99, Maximum und die Zahl
 * der Deadline-Ueberschreitungen.
 *
 * HARTE FAILS nur bei: Guard-Verstoss im Audio-Thread, NaN/Inf in der
 * Ausgabe, Absturz, Nicht-Erholung nach Ueberlast. Die Zeitwerte sind REPORT,
 * KEINE Schwelle (keine flaky CI). Die Deadline-Spalte ist ebenfalls reiner
 * Report.
 */

#define _POSIX_C_SOURCE 199309L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>

#include "pl_rt_guard.h"
#include "pl_poly_engine.h"
#include "pl_bend.h"
#include "pl_midi_out.h"
#include "pl_midi_delay.h"

/* ------------------------------------------------------------------ */
/*                        Feste Parameter                              */
/* ------------------------------------------------------------------ */

#define LOAD_SR              ( 48000 )
#define LOAD_FFT             ( 1024 )
#define LOAD_OSAMP           ( 4 )
#define LOAD_N               ( 8192 )   /* Samples je Matrix-Szenario */
#define LOAD_SEG_N           ( 2048 )   /* Samples je Config-Segment */
#define LOAD_OVERLOAD_N      ( 6144 )   /* 12 Phasen x 512 Samples */
#define LOAD_MAX_BLOCK       ( 1024 )
#define LOAD_MAX_BLOCKS      ( 40000 )
#define LOAD_MAX_ROWS        ( 32 )
#define LOAD_PI              ( 3.14159265358979323846 )

#define LOAD_SEED_BASE       ( 0x1BADB002u )

/* ------------------------------------------------------------------ */
/*                        Globale Puffer                              */
/* ------------------------------------------------------------------ */

static float  g_in[LOAD_N];
static float  g_inR[LOAD_N];
static float  g_out[LOAD_N];
static float  g_outR[LOAD_N];
static float  g_chunkIn[LOAD_MAX_BLOCK];
static float  g_chunkOut[LOAD_MAX_BLOCK];

static double g_dur[LOAD_MAX_BLOCKS];
static double g_sort[LOAD_MAX_BLOCKS];

static int g_fail = 0;
static volatile double g_busy_sink = 0.0;

/* ------------------------------------------------------------------ */
/*                          Ergebnistabelle                          */
/* ------------------------------------------------------------------ */

typedef struct {
    char        name[80];
    int         blockSize;
    long        blocks;
    double      meanUs;
    double      p99Us;
    double      maxUs;
    double      budgetUs;
    long        misses;
    const char* note;
} LoadRow;

static LoadRow g_rows[LOAD_MAX_ROWS];
static int     g_nrows = 0;

/* ------------------------------------------------------------------ */
/*                       Zeit und Signal                              */
/* ------------------------------------------------------------------ */

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t load_xorshift32(uint32_t* s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

/* Deterministisches Signal (Seed + Sample-Index + feste Tonfrequenz). */
static void build_signal(float* buf, int n, uint32_t seed, double freq)
{
    uint32_t s = seed;
    int i;
    for (i = 0; i < n; i++) {
        const double t = (double)i;
        double tone = 0.35 * sin(2.0 * LOAD_PI * freq * t / (double)LOAD_SR)
                    + 0.18 * sin(2.0 * LOAD_PI * (freq * 3.0) * t
                               / (double)LOAD_SR);
        uint32_t x = load_xorshift32(&s);
        double noise = ((double)(x >> 8) / 8388608.0) - 1.0;
        buf[i] = (float)(tone + 0.08 * noise);
    }
}

static void busy_work(double seconds)
{
    double t0 = now_sec();
    double x = 0.0;
    while (now_sec() - t0 < seconds) {
        int i;
        for (i = 0; i < 1000; i++)
            x += (double)i * 1.0e-9;
    }
    g_busy_sink += x;
}

/* ------------------------------------------------------------------ */
/*                     Audio-Thread (simuliert)                       */
/* ------------------------------------------------------------------ */

typedef void (*LoadWorkerFn)(void*);

typedef struct {
    LoadWorkerFn fn;
    void*        ctx;
} LoadThreadArg;

static void* load_thread_entry(void* p)
{
    LoadThreadArg* a = (LoadThreadArg*)p;
    a->fn(a->ctx);
    return NULL;
}

static int run_audio_thread(LoadWorkerFn fn, void* ctx)
{
    LoadThreadArg a;
    pthread_t t;

    a.fn = fn;
    a.ctx = ctx;
    if (pthread_create(&t, NULL, load_thread_entry, &a) != 0)
        return 0;
    pthread_join(t, NULL);
    return 1;
}

/* ------------------------------------------------------------------ */
/*                    Guard-Auswertung / Reporting                    */
/* ------------------------------------------------------------------ */

static void report_guard(const char* where)
{
    int n;
    int i;

    if (!pl_rt_guard_mechanism_available())
        return;   /* inaktiver Guard: kein PASS/FAIL, INFO steht in main() */

    n = pl_rt_guard_violation_count();
    if (n == 0) {
        printf("[PASS] RT-Guard %-18s: keine Verstoesse\n", where);
        return;
    }

    printf("[FAIL] RT-Guard %s: %d Verstoss/Verstoesse im Audio-Thread\n",
           where, n);
    for (i = 0; i < n; i++) {
        const char* ph = NULL;
        const char* kd = NULL;
        if (pl_rt_guard_violation_at(i, &ph, &kd))
            printf("       #%d phase=%s kind=%s\n", i,
                   (ph != NULL) ? ph : "?", (kd != NULL) ? kd : "?");
    }
    g_fail++;
}

static int cmp_double(const void* a, const void* b)
{
    double x = *(const double*)a;
    double y = *(const double*)b;
    if (x < y) return -1;
    if (x > y) return  1;
    return 0;
}

static void add_row(const char* name, int blockSize, long blocks,
                    const double* dur, double budgetSec, const char* note)
{
    LoadRow* r;
    long i;
    double sum = 0.0;
    double mx  = 0.0;
    long miss  = 0;

    if (g_nrows >= LOAD_MAX_ROWS)
        return;

    r = &g_rows[g_nrows++];
    snprintf(r->name, sizeof(r->name), "%s", name);
    r->blockSize = blockSize;
    r->blocks    = blocks;
    r->budgetUs  = budgetSec * 1e6;
    r->note      = note;

    if (blocks <= 0) {
        r->meanUs = r->p99Us = r->maxUs = 0.0;
        r->misses = 0;
        return;
    }

    for (i = 0; i < blocks; i++) {
        double d = dur[i];
        sum += d;
        if (d > mx)
            mx = d;
        if (d > budgetSec)
            miss++;
        g_sort[i] = d;
    }

    r->meanUs = (sum / (double)blocks) * 1e6;
    r->maxUs  = mx * 1e6;
    r->misses = miss;

    qsort(g_sort, (size_t)blocks, sizeof(double), cmp_double);
    {
        int p = (int)(0.99 * (double)(blocks - 1));
        if (p < 0) p = 0;
        if (p >= (int)blocks) p = (int)blocks - 1;
        r->p99Us = g_sort[p] * 1e6;
    }
}

/* ------------------------------------------------------------------ */
/*                    Poly-Engine-Szenarien                           */
/* ------------------------------------------------------------------ */

static PL_PolyEngine* poly_init(int nch, int fft, int osamp)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;
    pl_poly_engine_set_fft_size(e, fft, osamp);
    pl_poly_engine_prepare(e, (double)LOAD_SR, nch, 1024);
    pl_poly_engine_set_max_voices(e, 8);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(e, 0.0f);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_note_on(e, 57, 100);
    return e;
}

static const char* poly_phase(int bs)
{
    switch (bs) {
        case 1:    return "poly block=1";
        case 64:   return "poly block=64";
        case 128:  return "poly block=128";
        case 512:  return "poly block=512";
        case 1024: return "poly block=1024";
        default:   return "poly block=?";
    }
}

typedef struct {
    PL_PolyEngine* poly;
    int            blockSize;
    int            nch;
    const float*   in;
    const float*   inR;
    float*         out;
    float*         outR;
    long           n;
    long           durStart;
    long           blocks;
    int            finite;
} PolyJob;

static void poly_worker(void* ctx)
{
    PolyJob* j = (PolyJob*)ctx;
    long pos = 0;
    long bi  = j->durStart;
    int  nch = j->nch;

    while (pos < j->n) {
        int nb = j->blockSize;
        int k;
        const float* pin[2];
        float* pout[2];

        if (pos + nb > j->n)
            nb = (int)(j->n - pos);

        pin[0]  = j->in + pos;
        pout[0] = j->out + pos;
        if (nch > 1) {
            pin[1]  = j->inR + pos;
            pout[1] = j->outR + pos;
        }

        {
            double t0 = now_sec();
            pl_rt_guard_enter(poly_phase(j->blockSize));
            pl_poly_engine_process(j->poly, pin, pout, nch, nb);
            pl_rt_guard_exit();
            g_dur[bi++] = now_sec() - t0;
        }

        for (k = 0; k < nb; k++) {
            if (!isfinite(j->out[pos + k]))
                j->finite = 0;
            if (nch > 1 && !isfinite(j->outR[pos + k]))
                j->finite = 0;
        }

        pos += nb;
    }

    j->blocks = bi - j->durStart;
}

static void run_block_matrix(int bs)
{
    PL_PolyEngine* poly = poly_init(1, LOAD_FFT, LOAD_OSAMP);
    PolyJob job;
    char    name[64];

    if (poly == NULL) {
        printf("[FAIL] poly_init (matrix block=%d)\n", bs);
        g_fail++;
        return;
    }

    build_signal(g_in, LOAD_N, LOAD_SEED_BASE + (uint32_t)(100 + bs), 220.0);

    pl_rt_guard_reset();
    memset(&job, 0, sizeof(job));
    job.poly      = poly;
    job.blockSize = bs;
    job.nch       = 1;
    job.in        = g_in;
    job.out       = g_out;
    job.n         = LOAD_N;
    job.durStart  = 0;
    job.finite    = 1;

    if (!run_audio_thread(poly_worker, &job)) {
        printf("[FAIL] Audio-Thread (matrix block=%d)\n", bs);
        g_fail++;
    }

    snprintf(name, sizeof(name), "poly block=%d", bs);
    report_guard(name);
    add_row(name, bs, job.blocks, g_dur, (double)bs / (double)LOAD_SR, NULL);

    if (!job.finite) {
        printf("[FAIL] %s: NaN/Inf in der Ausgabe\n", name);
        g_fail++;
    }

    pl_poly_engine_destroy(&poly);
}

/* Konfigurationswechsel: FFT 1024/osamp4 -> 2048/osamp8 -> Stereo. Der
 * Neuaufbau (prepare) allokiert und laeuft deshalb AUSSERHALB der
 * geschuetzten Region (Message-Thread). Nur die Verarbeitung ist geschuetzt. */
static void run_config_switch(void)
{
    PL_PolyEngine* poly = poly_init(1, 1024, 4);
    PolyJob job;
    int     total = 0;
    int     finite = 1;
    const int bs = 128;
    char    name[80];

    if (poly == NULL) {
        printf("[FAIL] poly_init (config_switch)\n");
        g_fail++;
        return;
    }

    build_signal(g_in,  LOAD_SEG_N * 3, LOAD_SEED_BASE + 200u, 220.0);
    build_signal(g_inR, LOAD_SEG_N * 3, LOAD_SEED_BASE + 201u, 330.0);

    pl_rt_guard_reset();

    /* Segment 1: mono, FFT 1024 / osamp 4. */
    memset(&job, 0, sizeof(job));
    job.poly = poly; job.blockSize = bs; job.nch = 1;
    job.in = g_in; job.out = g_out; job.n = LOAD_SEG_N;
    job.durStart = 0; job.finite = 1;
    if (!run_audio_thread(poly_worker, &job)) { printf("[FAIL] Segment 1\n"); g_fail++; }
    total += (int)job.blocks;
    if (!job.finite) finite = 0;

    /* Rekonfiguration (Message-Thread, ausserhalb der Region). */
    pl_poly_engine_set_fft_size(poly, 2048, 8);
    pl_poly_engine_prepare(poly, (double)LOAD_SR, 1, 1024);
    pl_poly_engine_set_max_voices(poly, 8);
    pl_poly_engine_set_reference(poly, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(poly, 0.0f);
    pl_poly_engine_set_detected_f0(poly, 220.0f, 1);
    pl_poly_engine_set_dry_wet(poly, 1.0f);
    pl_poly_engine_note_on(poly, 57, 100);

    /* Segment 2: mono, FFT 2048 / osamp 8. */
    memset(&job, 0, sizeof(job));
    job.poly = poly; job.blockSize = bs; job.nch = 1;
    job.in = g_in + LOAD_SEG_N; job.out = g_out + LOAD_SEG_N;
    job.n = LOAD_SEG_N; job.durStart = total; job.finite = 1;
    if (!run_audio_thread(poly_worker, &job)) { printf("[FAIL] Segment 2\n"); g_fail++; }
    total += (int)job.blocks;
    if (!job.finite) finite = 0;

    /* Kanalwechsel auf Stereo (Message-Thread). */
    pl_poly_engine_prepare(poly, (double)LOAD_SR, 2, 1024);
    pl_poly_engine_set_max_voices(poly, 8);
    pl_poly_engine_set_reference(poly, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(poly, 0.0f);
    pl_poly_engine_set_detected_f0(poly, 220.0f, 1);
    pl_poly_engine_set_dry_wet(poly, 1.0f);
    pl_poly_engine_note_on(poly, 57, 100);

    /* Segment 3: stereo. */
    memset(&job, 0, sizeof(job));
    job.poly = poly; job.blockSize = bs; job.nch = 2;
    job.in = g_in + 2 * LOAD_SEG_N;   job.inR = g_inR + 2 * LOAD_SEG_N;
    job.out = g_out + 2 * LOAD_SEG_N; job.outR = g_outR + 2 * LOAD_SEG_N;
    job.n = LOAD_SEG_N; job.durStart = total; job.finite = 1;
    if (!run_audio_thread(poly_worker, &job)) { printf("[FAIL] Segment 3\n"); g_fail++; }
    total += (int)job.blocks;
    if (!job.finite) finite = 0;

    snprintf(name, sizeof(name),
             "config_switch FFT1024->2048 osamp4->8 ch1->2");
    report_guard("config_switch");
    add_row(name, bs, total, g_dur, (double)bs / (double)LOAD_SR, NULL);

    if (!finite) {
        printf("[FAIL] config_switch: NaN/Inf in der Ausgabe\n");
        g_fail++;
    }

    pl_poly_engine_destroy(&poly);
}

/* ------------------------------------------------------------------ */
/*                    Noten- und Bend-Sturm                           */
/* ------------------------------------------------------------------ */

typedef struct {
    PL_PolyEngine* poly;
    PL_Bend*       bend;
    PL_MidiOut*    mo;
    PL_MidiDelay*  md;
    int            blockSize;
    long           n;
    long           durStart;
    long           blocks;
    int            finite;
    int            evCount;
} StormJob;

static void storm_worker(void* ctx)
{
    StormJob* j = (StormJob*)ctx;
    long pos = 0;
    long bi  = j->durStart;
    int  noteCursor = 0;
    PL_PitchResult res;

    memset(&res, 0, sizeof(res));
    res.f0         = 220.0f;
    res.f0Fast     = 220.0f;
    res.confidence = 0.9f;
    res.rms        = 0.3f;
    res.voiced     = 1;
    res.midiNote   = 57;
    res.cents      = 0.0f;

    while (pos < j->n) {
        int nb = j->blockSize;
        int k;
        const float* pin[1];
        float* pout[1];
        double t0;

        if (pos + nb > j->n)
            nb = (int)(j->n - pos);

        t0 = now_sec();
        pl_rt_guard_enter("note_bend_storm");

        /* MIDI-Module im geschuetzten Audio-Pfad (keine Allokation erlaubt). */
        {
            PL_MidiEvent evs[8];
            int ne = pl_midi_out_process(j->mo, &res, 0.00533f, evs, 8);
            for (k = 0; k < ne; k++)
                (void)pl_midi_delay_push(j->md, (long long)(pos + k), &evs[k]);
            {
                PL_MidiEvent got[8];
                int offs[8];
                (void)pl_midi_delay_pop(j->md, (long long)pos, nb, got, offs, 8);
            }
            j->evCount += ne;
        }

        /* Viele Noten-/Bend-Events an Offset 0. */
        for (k = 0; k < 4; k++) {
            int note = 60 + ((noteCursor * 7 + k * 3) % 12);
            if (((noteCursor + k) & 1) == 0)
                (void)pl_poly_engine_note_on(j->poly, note, 100);
            else
                pl_poly_engine_note_off(j->poly, note);
            j->evCount++;
        }
        {
            int b14 = 4096 + ((noteCursor * 977) % 12288);
            pl_bend_set_bend14(j->bend, b14);
            pl_bend_advance(j->bend, 1);
            pl_poly_engine_set_pitch_offset_semitones(j->poly,
                                                      pl_bend_get_semis(j->bend));
        }
        noteCursor++;

        /* Offset 0: erstes Sample. */
        pin[0]  = g_in + pos;
        pout[0] = g_out + pos;
        pl_poly_engine_process(j->poly, pin, pout, 1, 1);

        /* Mitte: weitere Events, dann Samples [1 .. nb-2]. */
        if (nb > 2) {
            int mid = nb - 2;
            int note = 60 + ((noteCursor * 5) % 12);
            (void)pl_poly_engine_note_on(j->poly, note, 90);
            j->evCount++;
            pl_bend_set_bend14(j->bend, 8192 + ((noteCursor * 1301) % 4096));
            pl_bend_advance(j->bend, 1);
            pl_poly_engine_set_pitch_offset_semitones(j->poly,
                                                      pl_bend_get_semis(j->bend));
            pin[0]  = g_in + pos + 1;
            pout[0] = g_out + pos + 1;
            pl_poly_engine_process(j->poly, pin, pout, 1, mid);
        }

        /* Letzter Sample-Index: Events + 1 Sample. */
        {
            int note = 60 + ((noteCursor * 11) % 12);
            pl_poly_engine_note_off(j->poly, note);
            pl_bend_set_bend14(j->bend, 8192);
            pl_bend_advance(j->bend, 1);
            pl_poly_engine_set_pitch_offset_semitones(j->poly,
                                                      pl_bend_get_semis(j->bend));
            j->evCount++;
            pin[0]  = g_in + pos + nb - 1;
            pout[0] = g_out + pos + nb - 1;
            pl_poly_engine_process(j->poly, pin, pout, 1, 1);
        }

        pl_rt_guard_exit();
        g_dur[bi++] = now_sec() - t0;

        for (k = 0; k < nb; k++) {
            if (!isfinite(g_out[pos + k]))
                j->finite = 0;
        }

        pos += nb;
    }

    j->blocks = bi - j->durStart;
}

static void run_storm(int bs, int n)
{
    StormJob      job;
    PL_Bend       bend;
    char          name[80];
    PL_PolyEngine* poly = pl_poly_engine_create();
    PL_MidiOut*    mo   = pl_midi_out_create();
    PL_MidiDelay*  md   = pl_midi_delay_create(64);

    if (poly == NULL || mo == NULL || md == NULL) {
        printf("[FAIL] storm: Initialisierung fehlgeschlagen\n");
        g_fail++;
        if (poly != NULL) pl_poly_engine_destroy(&poly);
        if (mo != NULL)   pl_midi_out_destroy(&mo);
        if (md != NULL)   pl_midi_delay_destroy(&md);
        return;
    }

    pl_poly_engine_set_fft_size(poly, LOAD_FFT, LOAD_OSAMP);
    pl_poly_engine_prepare(poly, (double)LOAD_SR, 1, 1024);
    pl_poly_engine_set_max_voices(poly, 8);
    pl_poly_engine_set_reference(poly, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(poly, 0.0f);
    pl_poly_engine_set_detected_f0(poly, 220.0f, 1);
    pl_poly_engine_set_dry_wet(poly, 1.0f);

    pl_bend_init(&bend, (double)LOAD_SR);
    pl_bend_set_range(&bend, 2);

    pl_midi_out_setBendRange(mo, 2);
    pl_midi_delay_set_delay(md, 0);

    build_signal(g_in, n, LOAD_SEED_BASE + 300u + (uint32_t)bs, 220.0);

    pl_rt_guard_reset();
    memset(&job, 0, sizeof(job));
    job.poly      = poly;
    job.bend      = &bend;
    job.mo        = mo;
    job.md        = md;
    job.blockSize = bs;
    job.n         = n;
    job.durStart  = 0;
    job.finite    = 1;

    if (!run_audio_thread(storm_worker, &job)) {
        printf("[FAIL] storm: Audio-Thread\n");
        g_fail++;
    }

    snprintf(name, sizeof(name), "note_bend_storm block=%d", bs);
    report_guard(name);
    add_row(name, bs, job.blocks, g_dur, (double)bs / (double)LOAD_SR, NULL);

    printf("[INFO] %-28s: %ld Bloecke, %d Events\n",
           name, job.blocks, job.evCount);

    if (!job.finite) {
        printf("[FAIL] %s: NaN/Inf in der Ausgabe\n", name);
        g_fail++;
    }

    pl_midi_delay_destroy(&md);
    pl_midi_out_destroy(&mo);
    pl_poly_engine_destroy(&poly);
}

/* ------------------------------------------------------------------ */
/*                   Ueberlast / Absurdwerte                          */
/* ------------------------------------------------------------------ */

typedef struct {
    PL_PolyEngine* poly;
    int            blockSize;
    long           n;
    long           durStart;
    long           blocks;
    int            finite;
    double         recoverySum;
    long           recoverySamples;
} OverloadJob;

static void overload_worker(void* ctx)
{
    OverloadJob* j = (OverloadJob*)ctx;
    long pos = 0;
    long bi  = j->durStart;
    long n   = j->n;
    long recStart = n - 1024;

    while (pos < n) {
        int nb = j->blockSize;
        int k;
        long phase;
        const float* pin[1];
        float* pout[1];
        double t0;

        if (pos + nb > n)
            nb = (int)(n - pos);

        phase = pos / 512;

        for (k = 0; k < nb; k++) {
            long idx = pos + k;
            float x;
            if (phase == 1) {
                x = 0.0f;                       /* Stille */
            } else if (phase == 2) {
                x = 0.5f;                       /* DC */
            } else if (phase == 3) {
                int m = (int)(idx % 3);         /* Inf/NaN */
                x = (m == 0) ? (float)INFINITY
                  : (m == 1) ? (float)-INFINITY
                             : (float)NAN;
            } else {
                x = g_in[idx];                  /* Normal */
            }
            g_chunkIn[k] = x;
        }

        pin[0]  = g_chunkIn;
        pout[0] = g_chunkOut;

        t0 = now_sec();
        pl_rt_guard_enter("poly overload");
        if (phase == 3)
            busy_work(0.004);                   /* kuenstliche Zusatzlast */
        pl_poly_engine_process(j->poly, pin, pout, 1, nb);
        pl_rt_guard_exit();
        g_dur[bi++] = now_sec() - t0;

        for (k = 0; k < nb; k++) {
            float y = g_chunkOut[k];
            if (!isfinite(y))
                j->finite = 0;
            if (pos + k >= recStart) {
                j->recoverySum += (double)y * (double)y;
                j->recoverySamples++;
            }
            g_out[pos + k] = y;
        }

        pos += nb;
    }

    j->blocks = bi - j->durStart;
}

static void run_overload(void)
{
    PL_PolyEngine* poly = poly_init(1, 1024, 4);
    OverloadJob job;
    const int   bs = 128;

    if (poly == NULL) {
        printf("[FAIL] poly_init (overload)\n");
        g_fail++;
        return;
    }

    build_signal(g_in, LOAD_OVERLOAD_N, LOAD_SEED_BASE + 400u, 220.0);

    pl_rt_guard_reset();
    memset(&job, 0, sizeof(job));
    job.poly      = poly;
    job.blockSize = bs;
    job.n         = LOAD_OVERLOAD_N;
    job.durStart  = 0;
    job.finite    = 1;

    if (!run_audio_thread(overload_worker, &job)) {
        printf("[FAIL] overload: Audio-Thread\n");
        g_fail++;
    }

    report_guard("overload");
    add_row("overload/silence/DC/inf-nan", bs, job.blocks, g_dur,
            (double)bs / (double)LOAD_SR,
            "kuenstliche Zusatzlast 4 ms in Phase inf/nan");

    if (!job.finite) {
        printf("[FAIL] overload: NaN/Inf in der Ausgabe\n");
        g_fail++;
    } else {
        printf("[PASS] overload: Ausgabe in allen Phasen finit "
               "(Stille/DC/Inf/NaN)\n");
    }

    {
        double rms = (job.recoverySamples > 0)
                   ? sqrt(job.recoverySum / (double)job.recoverySamples)
                   : 0.0;
        if (rms > 1e-6) {
            printf("[PASS] Erholung ohne Re-Init: RMS der letzten 1024 "
                   "Ausgabe-Samples = %.6g\n", rms);
        } else {
            printf("[FAIL] Erholung ohne Re-Init: RMS der letzten 1024 "
                   "Ausgabe-Samples = %.6g (zu klein)\n", rms);
            g_fail++;
        }
    }

    pl_poly_engine_destroy(&poly);
}

/* ------------------------------------------------------------------ */
/*                              main                                  */
/* ------------------------------------------------------------------ */

static void print_table(void)
{
    int i;

    printf("\n");
    printf("%-42s %6s %7s %11s %11s %11s %11s %9s\n",
           "Szenario", "Block", "Bloecke", "Mittel[us]", "p99[us]",
           "Max[us]", "Budget[us]", "Deadline");
    for (i = 0; i < g_nrows; i++) {
        const LoadRow* r = &g_rows[i];
        printf("%-42s %6d %7ld %11.2f %11.2f %11.2f %11.2f %9ld\n",
               r->name, r->blockSize, r->blocks,
               r->meanUs, r->p99Us, r->maxUs, r->budgetUs, r->misses);
        if (r->note != NULL)
            printf("    Hinweis: %s\n", r->note);
    }
    printf("\nHinweis: Zeitwerte und Deadline-Spalte sind REPORT, keine "
           "Schwelle (keine flaky CI).\n");
}

int main(void)
{
    static const int blocksizes[4] = { 1, 64, 512, 1024 };
    int i;

    printf("PitchLab Lastprofil (WP-02)\n");
    printf("SR=%d FFT=%d osamp=%d, simulierter Audio-Thread (pthread)\n",
           LOAD_SR, LOAD_FFT, LOAD_OSAMP);
    printf("RT-Guard: %s\n", pl_rt_guard_mechanism_name());

    if (!pl_rt_guard_mechanism_available()) {
        printf("[INFO] RT-Guard inaktiv: die Allokationspruefung entfaellt "
               "(PL_RT_CHECK=OFF). Zeit-/Finitheitspruefung laeuft trotzdem.\n");
    }

    for (i = 0; i < 4; i++)
        run_block_matrix(blocksizes[i]);

    run_config_switch();

    run_storm(128, 8192);
    run_storm(64, 4096);

    run_overload();

    print_table();

    printf("\nHarte Fehler: %d\n", g_fail);
    printf("%s\n", (g_fail == 0) ? "ALLE PASS" : "FEHLER");
    return (g_fail == 0) ? 0 : 1;
}
