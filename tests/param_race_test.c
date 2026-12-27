/*
 * PitchLab - Race-Nachweis (WP-32, Teilschritt 32c)
 *
 * ZWECK: Dies ist KEIN Reparaturtest, sondern ein reproduzierbarer NACHWEIS.
 * Der Test treibt die host-neutrale Instanz (pl_instance) mit einem echten
 * Audio-Thread (begin_block + process) und einem echten Control-Thread
 * (set_param + service) GLEICHZEITIG. Nach WP-32a (mechanische Atomik) und
 * WP-32b (blockgranulare Resolver-Konfiguration, atomarer Swap-Zeiger,
 * blockgranulare Glaettungs-Zeit) ist die Schreibseite datenrennfrei: der
 * Test ist jetzt SCHARF und muss unter TSan 0 Races melden.
 *
 * Der SKIP bleibt nur fuer NICHT-TSan-Laeufe sinnvoll: der Stresstest ist
 * ohne TSan-Interposition nicht aussagekraeftig (und wuerde den normalen
 * CI-Lauf nur verlangsamen). Er laeuft daher nur mit PL_RACE_STRESS=1; der
 * TSan-Schritt in scripts/ci.sh setzt diese Variable jetzt und ist damit Teil
 * des Gates (Race-Stresstest).
 *
 * Thread-Vertrag (aus pl_instance.h):
 *   Thread A (Audio)  : pl_instance_begin_block / pl_instance_process
 *   Thread B (Control): pl_instance_set_param / pl_instance_service
 *                       (service GENAU EIN Control-Thread)
 *
 * Aufbau:
 *   - Gemeinsamer `_Atomic float live[PL_PARAM_COUNT]` ersetzt den Adapter-
 *     Cache. Thread B schreibt live + ruft pl_instance_set_param. Thread A
 *     kopiert live pro Block mit memory_order_relaxed in den PL_ParamBlock.
 *   - Thread A: RACE_BLOCKS x RACE_BLOCK Samples, Sinus 220 Hz + determinis-
 *     tisches Rauschen, alle 8 Bloecke Note-On/Note-Off. Ausgabe wird auf
 *     NaN/Inf geprueft und FNV-1a-gehasht.
 *   - Thread B: RACE_ITERS Setter-Aufrufe (Wert wandert je Parameter durch
 *     seinen Deskriptor-Bereich), alle 50 Iterationen fftSize/oversampling
 *     toggeln, periodisch pitchSource FREE/MIDI_MONO/MIDI_POLY wechseln und
 *     pl_instance_service() aufrufen.
 *
 * Abschluss:
 *   - kein Crash (wir erreichen die Auswertung),
 *   - Ausgabe endlich (NaN/Inf-Zaehler == 0),
 *   - Determinismus der Kerns ohne parallele Setter: zwei komplette,
 *     einstraengige Referenzlaeufe muessen bit-identisch hashen.
 *
 * Hinweis: Unter TSan ist ein FAIL des TSan-Runtimes (Race gefunden) der
 * ERWARTETE Befund. Die internen Pruefungen dieses Programms (finit,
 * Determinismus) sind davon unabhaengig.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>

#include "pl_instance.h"
#include "pl_params.h"

/* ------------------------------------------------------------------ */
/*                          Konfiguration                              */
/* ------------------------------------------------------------------ */

#define RACE_SR           ( 48000 )
#define RACE_BLOCK        ( 256 )
#define RACE_BLOCKS       ( 2000 )   /* Audio-Bloecke */
#define RACE_ITERS        ( 5000 )   /* Setter-Iterationen */
#define RACE_DET_BLOCKS   ( 512 )    /* einstraengiger Referenzlauf */
#define RACE_SEED_AUDIO   ( 0x1BADB002u )
#define RACE_SEED_DET     ( 0x0FEEDFACu )
#define RACE_PI           ( 3.14159265358979323846 )

#define RACE_MAX_OUT      ( PL_INSTANCE_MAX_OUT_EVENTS )

/* ------------------------------------------------------------------ */
/*                       Gemeinsamer Adapter-Ersatz                   */
/* ------------------------------------------------------------------ */

/* "Adapter-Cache": Thread B schreibt, Thread A liest pro Block (relaxed,
 * weil nur die Uebernahme in den Snapshot zaehlt - die eigentliche
 * Race-Quelle liegt in den Modul-Settern, nicht hier). */
static _Atomic float g_live[PL_PARAM_COUNT];

/* Diagnose-Zaehler (nur zur Zuordnung der TSan-Reports). */
static _Atomic long g_blocks_done;
static _Atomic long g_setter_calls;
static _Atomic long g_reconf_count;
static _Atomic long g_naninf;
static unsigned long long g_parallel_hash;

/* Ergebnis der internen Pruefungen. */
static int g_fail = 0;

/* ------------------------------------------------------------------ */
/*                              Helfer                                */
/* ------------------------------------------------------------------ */

static uint32_t xorshift32(uint32_t* s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static float rng_noise(uint32_t* s)
{
    uint32_t x = xorshift32(s);
    return ((float)(x >> 8) / 8388608.0f) - 1.0f;
}

static uint64_t fnv1a_update(uint64_t h, const float* a, int n)
{
    const unsigned char* p = (const unsigned char*)a;
    int i;
    for (i = 0; i < n * (int)sizeof(float); i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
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

/* Deterministischer Wert fuer Parameter `id` in Iteration `k`: wandert
 * innerhalb des Deskriptor-Bereichs, respektiert Typ/Step. */
static double param_value(int id, int k)
{
    const PL_ParamDesc* d = pl_params_at(id);
    double phase, v;
    if (d == NULL)
        return 0.0;
    phase = (double)((k * 37 + id * 11) % 1000) / 1000.0;
    v = d->min + (d->max - d->min) * phase;
    if (d->type == PL_PARAM_BOOL)
        v = (phase > 0.5) ? 1.0 : 0.0;
    else if (d->type == PL_PARAM_INT || d->type == PL_PARAM_CHOICE)
        v = floor(v + 0.5);
    if (v < d->min) v = d->min;
    if (v > d->max) v = d->max;
    return v;
}

/* ------------------------------------------------------------------ */
/*                    Thread A: Audio-Verarbeitung                    */
/* ------------------------------------------------------------------ */

typedef struct {
    PL_Instance* inst;
} AudioCtx;

static void* audio_thread(void* arg)
{
    AudioCtx* ctx = (AudioCtx*)arg;
    PL_Instance* inst = ctx->inst;

    float in0[RACE_BLOCK], in1[RACE_BLOCK];
    float out0[RACE_BLOCK], out1[RACE_BLOCK];
    PL_ParamBlock block;
    uint32_t seed = RACE_SEED_AUDIO;
    uint64_t hash = 1469598103934665603ull; /* FNV-1a 64 Basis */
    uint32_t gen = 0;
    int b, n, i;

    block_defaults(&block);

    for (b = 0; b < RACE_BLOCKS; b++) {
        const float* in[2];
        float* out[2];
        PL_MidiInEvent evs[2] = {0};

        PL_MidiOutEvent oev[RACE_MAX_OUT];
        int nev = 0, no = 0;

        /* Testsignal: Sinus 220 Hz + deterministisches Rauschen. */
        for (n = 0; n < RACE_BLOCK; n++) {
            const double t = (double)(b * RACE_BLOCK + n);
            double tone = 0.30 * sin(2.0 * RACE_PI * 220.0 * t / (double)RACE_SR);
            in0[n] = (float)(tone + 0.05 * (double)rng_noise(&seed));
            in1[n] = in0[n];
        }

        /* Block-Snapshot aus dem Adapter-Cache (relaxed). */
        for (i = 0; i < PL_PARAM_COUNT; i++)
            block.value[i] = atomic_load_explicit(&g_live[i],
                                                  memory_order_relaxed);
        block.generation = gen++;

        /* Alle 8 Bloecke Note-On/Note-Off (Offset 0). */
        if ((b % 8) == 0) {
            memset(&evs[nev], 0, sizeof(evs[nev]));
            evs[nev].sampleOffset = 0;
            evs[nev].type = PL_MIDIIN_NOTE_ON;
            evs[nev].channel = 1;
            evs[nev].note = 60;
            evs[nev].velocity = 100;
            nev++;
        } else if ((b % 8) == 4) {
            memset(&evs[nev], 0, sizeof(evs[nev]));
            evs[nev].sampleOffset = 0;
            evs[nev].type = PL_MIDIIN_NOTE_OFF;
            evs[nev].channel = 1;
            evs[nev].note = 60;
            nev++;
        }

        in[0] = in0; in[1] = in1;
        out[0] = out0; out[1] = out1;

        pl_instance_begin_block(inst, &block);
        pl_instance_process(inst, (const float* const*)in, out, 2, 2,
                            RACE_BLOCK, evs, nev, oev, RACE_MAX_OUT, &no);

        /* Ausgabe pruefen und hashen. */
        for (n = 0; n < RACE_BLOCK; n++) {
            if (!isfinite(out0[n]) || !isfinite(out1[n]))
                atomic_fetch_add_explicit(&g_naninf, 1,
                                          memory_order_relaxed);
        }
        hash = fnv1a_update(hash, out0, RACE_BLOCK);
        hash = fnv1a_update(hash, out1, RACE_BLOCK);

        atomic_fetch_add_explicit(&g_blocks_done, 1, memory_order_relaxed);
    }

    g_parallel_hash = hash;
    return NULL;
}

/* ------------------------------------------------------------------ */
/*                 Thread B: Control / Parameter-Sturm                */
/* ------------------------------------------------------------------ */

typedef struct {
    PL_Instance* inst;
    unsigned char* stateBlob;
    size_t stateSize;
} ControlCtx;

static void set_live_param(PL_Instance* inst, PL_ParamId id, double v)
{
    atomic_store_explicit(&g_live[id], (float)v, memory_order_relaxed);
    pl_instance_set_param(inst, id, v);
    atomic_fetch_add_explicit(&g_setter_calls, 1, memory_order_relaxed);
}

static void* control_thread(void* arg)
{
    ControlCtx* ctx = (ControlCtx*)arg;
    PL_Instance* inst = ctx->inst;
    int k;

    for (k = 0; k < RACE_ITERS; k++) {
        const int id = k % PL_PARAM_COUNT;
        const double wert = param_value(id, k);

        atomic_store_explicit(&g_live[id], (float)wert, memory_order_relaxed);
        pl_instance_set_param(inst, (PL_ParamId)id, wert);
        atomic_fetch_add_explicit(&g_setter_calls, 1, memory_order_relaxed);

        /* Alle 50 Iterationen fftSize/oversampling toggeln. */
        if ((k % 50) == 0) {
            const int even = ((k / 50) & 1) == 0;
            const int fftIdx = even ? 2 : 0;      /* 4096 <-> 1024 */
            const int osIdx  = even ? 0 : 1;      /* 4    <-> 8    */
            set_live_param(inst, PL_PARAM_FFT_SIZE, (double)fftIdx);
            set_live_param(inst, PL_PARAM_OVERSAMPLING, (double)osIdx);
            atomic_fetch_add_explicit(&g_reconf_count, 1,
                                      memory_order_relaxed);
        }

        /* Quellmodus periodisch wechseln: alle 7 pitchSource-Modi. */
        if ((k % 100) == 0) {
            static const double kSrc[7] = { 0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0 };
            const double src = kSrc[(k / 100) % 7];
            set_live_param(inst, PL_PARAM_PITCH_SOURCE, src);
        }

        /* Motor-, Lookahead-, Beatbox- und Freeze-Wechsel. */
        if ((k % 70) == 0) {
            set_live_param(inst, PL_PARAM_ENGINE_MOTOR,
                           (double)((k / 70) % 5));
            set_live_param(inst, PL_PARAM_FORMANT_LOOKAHEAD,
                           (double)(((k / 70) & 1) ? 1 : 0));
            set_live_param(inst, PL_PARAM_BEATBOX_BYPASS,
                           (double)(((k / 70) & 1) ? 1 : 0));
            set_live_param(inst, PL_PARAM_FREEZE_ACTIVE,
                           (double)(((k / 70) & 1) ? 1 : 0));
            set_live_param(inst, PL_PARAM_FREEZE_MODE,
                           (double)((k / 70) % 3));
            set_live_param(inst, PL_PARAM_FREEZE_PITCH_FOLLOW,
                           (double)(((k / 70) & 1) ? 1 : 0));
            set_live_param(inst, PL_PARAM_SUSTAIN_MODE,
                           (double)((k / 70) % 3));
            atomic_fetch_add_explicit(&g_reconf_count, 1,
                                      memory_order_relaxed);
        }

        /* Formant-Diagnose (UI-Leser) waehrend der Audio-Thread schreibt. */
        if ((k % 25) == 0) {
            float srcK[64], nnK[64], fac = 1.0f;
            int n;
            memset(nnK, 0, sizeof(nnK));
            n = pl_instance_get_formant_diag(inst, srcK, nnK, 64, &fac);
            (void)n;
            if (!isfinite(fac))
                atomic_fetch_add_explicit(&g_naninf, 1,
                                          memory_order_relaxed);
        }

        /* State-Load/Resync parallel zum Audio-Block. */
        if (ctx->stateBlob != NULL && ctx->stateSize > 0
            && (k % 200) == 0) {
            (void)pl_instance_state_load(inst, ctx->stateBlob,
                                         ctx->stateSize);
        }

        /* service ausschliesslich hier (Thread-Vertrag). */
        pl_instance_service(inst);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*         Einstraengiger Referenzlauf (Determinismus-Nachweis)       */
/* ------------------------------------------------------------------ */

static unsigned long long render_deterministic(int blocks)
{
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock block;
    float in0[RACE_BLOCK], in1[RACE_BLOCK];
    float out0[RACE_BLOCK], out1[RACE_BLOCK];
    uint32_t seed = RACE_SEED_DET;
    uint64_t hash = 1469598103934665603ull;
    uint32_t gen = 0;
    int b, n, i;

    if (inst == NULL)
        return 0ull;

    block_defaults(&block);
    if (pl_instance_prepare(inst, RACE_SR, RACE_BLOCK, 2, 2, &block) != 0) {
        pl_instance_destroy(&inst);
        return 0ull;
    }

    for (b = 0; b < blocks; b++) {
        const float* in[2];
        float* out[2];
        PL_MidiOutEvent oev[RACE_MAX_OUT];
        int no = 0;

        for (n = 0; n < RACE_BLOCK; n++) {
            const double t = (double)(b * RACE_BLOCK + n);
            double tone = 0.30 * sin(2.0 * RACE_PI * 220.0 * t / (double)RACE_SR);
            in0[n] = (float)(tone + 0.05 * (double)rng_noise(&seed));
            in1[n] = in0[n];
        }

        for (i = 0; i < PL_PARAM_COUNT; i++)
            block.value[i] = atomic_load_explicit(&g_live[i],
                                                  memory_order_relaxed);
        block.generation = gen++;

        in[0] = in0; in[1] = in1;
        out[0] = out0; out[1] = out1;

        pl_instance_begin_block(inst, &block);
        pl_instance_process(inst, (const float* const*)in, out, 2, 2,
                            RACE_BLOCK, NULL, 0, oev, RACE_MAX_OUT, &no);

        hash = fnv1a_update(hash, out0, RACE_BLOCK);
        hash = fnv1a_update(hash, out1, RACE_BLOCK);
    }

    pl_instance_release(inst);
    pl_instance_destroy(&inst);
    return hash;
}

/* ------------------------------------------------------------------ */
/*                               main                                 */
/* ------------------------------------------------------------------ */

int main(void)
{
    PL_Instance* inst;
    PL_ParamBlock initial;
    pthread_t tAudio, tControl;
    AudioCtx audioCtx;
    ControlCtx controlCtx;
    unsigned char* stateBlob = NULL;
    size_t stateSize = 0;
    unsigned long long det1, det2;
    long blocks, setters, reconfigs, naninf;
    int i;
    int rc;

    printf("== param_race (WP-32c Race-Nachweis) ==\n");
    printf("layout       : %d Parameter\n", PL_PARAM_COUNT);

    block_defaults(&initial);
    for (i = 0; i < PL_PARAM_COUNT; i++)
        atomic_store_explicit(&g_live[i], initial.value[i],
                              memory_order_relaxed);

    inst = pl_instance_create();
    if (inst == NULL) {
        printf("result       : FAIL (pl_instance_create)\n");
        return 1;
    }

    rc = pl_instance_prepare(inst, RACE_SR, RACE_BLOCK, 2, 2, &initial);
    if (rc != 0) {
        printf("result       : FAIL (pl_instance_prepare rc=%d)\n", rc);
        pl_instance_destroy(&inst);
        return 1;
    }

    /* Gueltigen State-Blob einmal sichern (fuer paralleles state_load). */
    stateBlob = (unsigned char*)calloc(8192u, 1u);
    if (stateBlob != NULL) {
        stateSize = pl_instance_state_save(inst, stateBlob, 8192u);
        if (stateSize == 0u) {
            free(stateBlob);
            stateBlob = NULL;
        }
    }

    /* --- echter Parallelbetrieb --- */
    audioCtx.inst = inst;
    controlCtx.inst = inst;
    controlCtx.stateBlob = stateBlob;
    controlCtx.stateSize = stateSize;
    if (pthread_create(&tAudio, NULL, audio_thread, &audioCtx) != 0) {
        printf("result       : FAIL (pthread_create audio)\n");
        pl_instance_destroy(&inst);
        return 1;
    }
    if (pthread_create(&tControl, NULL, control_thread, &controlCtx) != 0) {
        printf("result       : FAIL (pthread_create control)\n");
        pthread_join(tAudio, NULL);
        pl_instance_destroy(&inst);
        return 1;
    }
    pthread_join(tAudio, NULL);
    pthread_join(tControl, NULL);
    /* --- kein Crash bis hier === OK --- */

    blocks    = atomic_load_explicit(&g_blocks_done, memory_order_relaxed);
    setters   = atomic_load_explicit(&g_setter_calls, memory_order_relaxed);
    reconfigs = atomic_load_explicit(&g_reconf_count, memory_order_relaxed);
    naninf    = atomic_load_explicit(&g_naninf, memory_order_relaxed);

    printf("mode         : threaded (audio %d Bloecke + control %d Iters)\n",
           RACE_BLOCKS, RACE_ITERS);
    printf("blocks       : %ld x %d @ %d Hz\n", blocks, RACE_BLOCK, RACE_SR);
    printf("setterCalls  : %ld\n", setters);
    printf("reconfs      : %ld\n", reconfigs);
    printf("nan/inf      : %ld\n", naninf);
    printf("hash(par)    : 0x%016llx\n", g_parallel_hash);

    if (blocks != RACE_BLOCKS) {
        printf("  [FAIL] Audio-Thread hat nicht alle Bloecke verarbeitet\n");
        g_fail = 1;
    }
    if (naninf != 0) {
        printf("  [FAIL] Ausgabe enthaelt NaN/Inf (%ld)\n", naninf);
        g_fail = 1;
    }

    /* --- Determinismus: zwei einstraengige Referenzlaeufe --- */
    det1 = render_deterministic(RACE_DET_BLOCKS);
    det2 = render_deterministic(RACE_DET_BLOCKS);
    printf("detRun1      : 0x%016llx\n", det1);
    printf("detRun2      : 0x%016llx\n", det2);
    printf("detStable    : %s\n", (det1 == det2 && det1 != 0ull) ? "yes" : "NO");
    if (det1 == 0ull || det1 != det2) {
        printf("  [FAIL] Referenzlauf nicht deterministisch\n");
        g_fail = 1;
    }

    pl_instance_release(inst);
    pl_instance_destroy(&inst);
    free(stateBlob);

    printf("result       : %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
