/*
 * PitchLab - Reconfig-Anforderungen, service() und Latenz-Hoheit (WP-33)
 *
 * Reines C11, keine Host-Abhaengigkeit. Prueft den Request-Vertrag aus
 * pl_instance.h:
 *   R1  Sturm: 200 Wechsel ueber ALLE Kategorien (FFT/Oversampling, Kanaele,
 *       maxVoices, Modus) mit service() dazwischen -> aktive Konfiguration ==
 *       zuletzt gewuenschter Wert JE KATEGORIE, pending == 0, finit.
 *   R2  Hoechstens EIN Umbau je service() und Kategorie (PL_RequestStats).
 *   R3  Kein Umbau im Audio-Thread: RT-Guard ueber begin_block/process sauber;
 *       der Codec fordert waehrend/nach process() KEINE Re-Init an, die
 *       Anwendungszaehler bleiben konstant.
 *   R4  Alte Konfiguration bleibt aktiv: waehrend pending == 1 liefert
 *       pl_instance_latency() den alten Wert; erst nach der Aktivierung den
 *       neuen. Ausgabe bleibt endlich.
 *   R5  Kanalwechsel Mono->Stereo->Mono als Anforderung: aktive Kanalzahl folgt
 *       erst nach Aktivierung, Dry bleibt latenzrichtig, beide Kanaele stimmen,
 *       kein Klick (Methodik wie tests/mix_test.c: max|d|/rms < 0.5).
 *   R6  Determinismus: dieselbe Sequenz zweimal -> derselbe Hash.
 *
 * Thread-Modell im Test: EIN Thread. begin_block/process = Audio-Pfad,
 * set_param/request_-Aufrufe/service = Control-Pfad. Der Nebenlaeufigkeits-
 * nachweis liegt in tests/param_race_test.c (TSan).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"

#define REQ_SR      ( 48000 )
#define REQ_N       ( 16384 )
#define REQ_BLOCK   ( 256 )
#define REQ_SEED    ( 0x1BADB002u )
#define REQ_PI      ( 3.14159265358979323846 )

static int g_failures = 0;
static long g_naninf = 0;

/* ------------------------------------------------------------------ */
/*                              Helfer                                */
/* ------------------------------------------------------------------ */

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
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

static uint32_t g_rng;

static void rng_seed(uint32_t s) { g_rng = (s != 0u) ? s : 1u; }

static uint32_t rng_next(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return x;
}

static float rng_float(void)
{
    return ((float)(rng_next() >> 8) / 8388608.0f) - 1.0f;
}

static void fill_noise(float* dst, int n, uint32_t seed, float amp)
{
    int i;
    rng_seed(seed);
    for (i = 0; i < n; i++)
        dst[i] = amp * rng_float();
}

static void fill_sine(float* dst, int n, double freq, float amp)
{
    int i;
    for (i = 0; i < n; i++)
        dst[i] = amp * (float)sin(2.0 * REQ_PI * freq * (double)i / (double)REQ_SR);
}

/* Ein Block durch die Instanz (keine MIDI-Events). */
static void render_one(PL_Instance* s, const PL_ParamBlock* b,
                       const float* in0, const float* in1,
                       float* out0, float* out1, int len, int nIn)
{
    const float* in[2];
    float* out[2];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, i;

    in[0] = in0;
    in[1] = (nIn > 1) ? in1 : NULL;
    out[0] = out0;
    out[1] = out1;

    pl_instance_begin_block(s, b);
    pl_instance_process(s, (const float* const*)in, out, nIn, 2, len,
                        NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);

    for (i = 0; i < len; ++i) {
        if (!isfinite(out0[i]) || !isfinite(out1[i]))
            g_naninf++;
    }
}

/* process()+service() bis nichts mehr aussteht. nIn steuert die Kanal-Anforderung. */
static int pump_until_idle(PL_Instance* s, const PL_ParamBlock* b,
                           const float* in0, const float* in1,
                           float* out0, float* out1, int nIn, int iterations)
{
    int it;
    pl_instance_service(s);
    for (it = 0; it < iterations; ++it) {
        if (pl_instance_reconfigure_pending(s) == 0)
            return 1;
        render_one(s, b, in0, in1, out0, out1, REQ_BLOCK, nIn);
        pl_instance_service(s);
    }
    return (pl_instance_reconfigure_pending(s) == 0) ? 1 : 0;
}

/* Klick-Metrik wie tests/mix_test.c: max|out[i]-out[i-1]| / rms(out). */
static double click_ratio(const float* out, int from, int to,
                          double* maxDeltaOut, double* rmsOut)
{
    double maxDelta = 0.0, sum = 0.0, rms, ratio;
    int i, n = 0;
    for (i = from; i < to; ++i) {
        const double d = fabs((double)out[i] - (double)out[i - 1]);
        if (d > maxDelta)
            maxDelta = d;
        sum += (double)out[i] * (double)out[i];
        n++;
    }
    rms = (n > 0) ? sqrt(sum / (double)n) : 0.0;
    ratio = (rms > 1e-12) ? (maxDelta / rms) : 0.0;
    if (maxDeltaOut != NULL) *maxDeltaOut = maxDelta;
    if (rmsOut != NULL)      *rmsOut = rms;
    return ratio;
}

/* ------------------------------------------------------------------ */
/*                         R1: Reconfig-Sturm                         */
/* ------------------------------------------------------------------ */

typedef struct {
    int fftIdx, osIdx, channels, voices, mode;
} Wish;

/* 200 Wechsel ueber alle Kategorien. Rendert waehrenddessen (Audio-Pfad) und
 * ruft service() dazwischen. Rueckgabe: 1 = aktive Konfiguration == letzter
 * Wunsch je Kategorie, pending == 0, finit. */
static int storm_run(PL_Instance* s, PL_ParamBlock* b,
                     int nWishes, Wish* last, uint64_t* outHash,
                     int* okFinal)
{
    static float in0[REQ_N], in1[REQ_N], o0[REQ_N], o1[REQ_N];
    int i, it;
    uint64_t h = 1469598103934665603ull;

    fill_noise(in0, REQ_N, REQ_SEED, 0.4f);
    fill_noise(in1, REQ_N, REQ_SEED ^ 0x55u, 0.3f);

    for (i = 0; i < nWishes; ++i) {
        const int cat = i % 5;
        const int pos = (i * 37) % (REQ_N - REQ_BLOCK);
        switch (cat) {
        case 0:
            last->fftIdx = i % 4;
            last->osIdx  = (i / 4) % 2;
            pl_instance_set_param(s, PL_PARAM_FFT_SIZE, last->fftIdx);
            pl_instance_set_param(s, PL_PARAM_OVERSAMPLING, last->osIdx);
            break;
        case 1:
            last->channels = (i % 2) ? 1 : 2;
            pl_instance_request_channels(s, last->channels);
            break;
        case 2:
            last->voices = 1 + (i % PL_MAX_VOICES);
            pl_instance_request_max_voices(s, last->voices);
            break;
        default:
            last->mode = i % 4;
            pl_instance_request_mode(s, last->mode);
            /* Wie der Adapter: der Block-Snapshot traegt denselben Modus,
             * sonst wuerde der Audio-Pfad den Poly-Zweig nie betreten und die
             * pending-Engine nie aktivieren. */
            b->value[PL_PARAM_PITCH_SOURCE] = (float)last->mode;
            break;
        }

        render_one(s, b, in0 + pos, in1 + pos, o0 + pos, o1 + pos,
                   REQ_BLOCK, last->channels);
        pl_instance_service(s);
    }

    /* Pumpen, bis die letzte Anforderung AKTIV ist. */
    {
        const int useCh = last->channels;
        for (it = 0; it < 3000; ++it) {
            if (pl_instance_reconfigure_pending(s) == 0)
                break;
            render_one(s, b, in0, in1, o0, o1, REQ_BLOCK, useCh);
            pl_instance_service(s);
        }
    }

    for (i = 0; i < REQ_N; ++i) {
        union { float f; uint32_t u; } cv;
        cv.f = o0[i];
        h ^= (uint64_t)cv.u;
        h *= 1099511628211ull;
    }
    *outHash = h;

    {
        PL_InstanceState st;
        int pending = pl_instance_reconfigure_pending(s);
        int actMode = pl_instance_active_mode(s);
        int actVoice = pl_instance_active_max_voices(s);
        int actCh = pl_instance_active_channels(s);
        int wantCh = (actMode == PL_SRC_MIDI_POLY) ? 2 : last->channels;
        int ok;

        pl_instance_state_get(s, &st);

        ok = (pending == 0)
          && (actMode == last->mode)
          && (actVoice == last->voices)
          && (actCh == wantCh)
          && (st.activeFft == pl_params_fft_size_from_index(last->fftIdx))
          && (st.activeOsamp == pl_params_oversampling_from_index(last->osIdx))
          && (g_naninf == 0);

        if (!ok) {
            char buf[320];
            snprintf(buf, sizeof(buf),
                     "pending=%d mode=%d/%d voices=%d/%d ch=%d/%d "
                     "fft=%d/%d os=%d/%d naninf=%ld",
                     pending, actMode, last->mode, actVoice, last->voices,
                     actCh, wantCh, st.activeFft,
                     pl_params_fft_size_from_index(last->fftIdx),
                     st.activeOsamp,
                     pl_params_oversampling_from_index(last->osIdx),
                     g_naninf);
            report("R1", 0, buf);
        }
        *okFinal = ok;
    }
    return *okFinal;
}

static int test_r1(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    Wish last;
    uint64_t hash = 0;
    int ok = 0;
    static float in0[REQ_N], in1[REQ_N], o0[REQ_N], o1[REQ_N];

    last.fftIdx = 2; last.osIdx = 0; last.channels = 2;
    last.voices = PL_MAX_VOICES; last.mode = PL_SRC_FREE;

    block_defaults(&b);
    fill_noise(in0, REQ_N, REQ_SEED, 0.4f);
    fill_noise(in1, REQ_N, REQ_SEED ^ 0x55u, 0.3f);

    /* Vorab ein Block, damit der Zustand initial "aktiv" ist. */
    (void)in0; (void)in1; (void)o0; (void)o1;

    s = pl_instance_create();
    if (s == NULL)
        return report("R1", 0, "create() NULL");
    if (pl_instance_prepare(s, REQ_SR, REQ_BLOCK, 2, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return report("R1", 0, "prepare() != 0");
    }

    storm_run(s, &b, 200, &last, &hash, &ok);

    if (ok) {
        char buf[220];
        snprintf(buf, sizeof(buf),
                 "200 Wechsel: aktiv==Wunsch (fft=%d os=%d ch=%d voices=%d "
                 "mode=%d), pending=0, naninf=0, hash=%016llx",
                 last.fftIdx, last.osIdx, last.channels, last.voices,
                 last.mode, (unsigned long long)hash);
        report("R1", 1, buf);
    }
    pl_instance_destroy(&s);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/*          R2: hoechstens ein Umbau je service() und Kategorie       */
/* ------------------------------------------------------------------ */

static int test_r2(void)
{
    static float in0[REQ_N], in1[REQ_N], o0[REQ_N], o1[REQ_N];
    PL_ParamBlock b;
    PL_Instance* s;
    int i, ok = 1, worst = 0;
    int lastCh = 2;

    block_defaults(&b);
    fill_noise(in0, REQ_N, REQ_SEED ^ 0x11u, 0.4f);
    fill_noise(in1, REQ_N, REQ_SEED ^ 0x12u, 0.3f);

    s = pl_instance_create();
    if (s == NULL)
        return report("R2", 0, "create() NULL");
    if (pl_instance_prepare(s, REQ_SR, REQ_BLOCK, 2, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return report("R2", 0, "prepare() != 0");
    }

    for (i = 0; i < 120; ++i) {
        PL_RequestStats before, after;
        int dE, dC, dV, dM, dMax;

        pl_instance_request_stats(s, &before);

        /* Zwei Wuensche in derselben Runde: sie muessen koalescieren. */
        switch (i % 4) {
        case 0:
            pl_instance_set_param(s, PL_PARAM_FFT_SIZE, (double)(i % 4));
            break;
        case 1:
            lastCh = (i % 2) ? 1 : 2;
            pl_instance_request_channels(s, lastCh);
            break;
        case 2:
            pl_instance_request_max_voices(s, 1 + (i % PL_MAX_VOICES));
            break;
        default:
            pl_instance_request_mode(s, i % 4);
            break;
        }
        pl_instance_request_channels(s, lastCh);

        render_one(s, &b, in0, in1, o0, o1, REQ_BLOCK, lastCh);
        pl_instance_service(s);

        pl_instance_request_stats(s, &after);
        dE = (int)(after.engineApplies  - before.engineApplies);
        dC = (int)(after.channelApplies - before.channelApplies);
        dV = (int)(after.voiceApplies   - before.voiceApplies);
        dM = (int)(after.modeApplies    - before.modeApplies);
        dMax = dE;
        if (dC > dMax) dMax = dC;
        if (dV > dMax) dMax = dV;
        if (dM > dMax) dMax = dM;
        if (dMax > worst) worst = dMax;

        if (dE > 1 || dC > 1 || dV > 1 || dM > 1)
            ok = 0;
    }

    {
        char buf[220];
        snprintf(buf, sizeof(buf),
                 "120 Runden mit service(): max Anwendungen je Kategorie und "
                 "Service = %d (erlaubt 1), naninf=%ld", worst, g_naninf);
        report("R2", ok && worst <= 1 && g_naninf == 0, buf);
    }
    pl_instance_destroy(&s);
    return (ok && worst <= 1 && g_naninf == 0) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/*          R3: kein Umbau im Audio-Thread                            */
/* ------------------------------------------------------------------ */

static int test_r3(void)
{
    static float in0[REQ_N], in1[REQ_N], o0[REQ_N], o1[REQ_N];
    PL_ParamBlock b;
    PL_Instance* s;
    PL_RequestStats before, after;
    PL_InstanceState st0, st1;
    int i, ok = 1, reinitWhileAudio = 0, it;
    int pendingBeforeService, activeBeforeService, activeAfter;

    block_defaults(&b);
    /* Stand nach WP-46 Schritt 4: FREE und MIDI_MONO laufen ueber den
     * Poly-Motor. Die Kanal-Umbau-Mechanik des Mono-Codec wird hier deshalb
     * ueber REFERENCE geprueft (bis Schritt 5 der einzige Modus auf dem
     * Codec-Pfad). Damit bleibt der Codec weiterhin unter Test. */
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
    fill_noise(in0, REQ_N, REQ_SEED ^ 0x21u, 0.5f);
    fill_noise(in1, REQ_N, REQ_SEED ^ 0x22u, 0.3f);

    /* Mono aufbauen (nIn = 1 -> aktive Kanalzahl 1). */
    s = pl_instance_create();
    if (s == NULL)
        return report("R3", 0, "create() NULL");
    if (pl_instance_prepare(s, REQ_SR, REQ_BLOCK, 1, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return report("R3", 0, "prepare() != 0");
    }

    /* Startservice: raeumt u. a. das Re-Init-Flag aus refreshParams() ab,
     * damit die folgenden Messungen wirklich den Audio-Pfad pruefen. */
    pl_instance_service(s);
    pl_instance_state_get(s, &st0);
    pl_instance_request_stats(s, &before);

    /* Audio-Thread simulieren: nIn = 2 fordert Stereo an - OHNE Umbau. */
    pl_rt_guard_reset();
    for (i = 0; i < 64; ++i) {
        pl_rt_guard_enter("R3 process nIn=2");
        render_one(s, &b, in0, in1, o0, o1, REQ_BLOCK, 2);
        pl_rt_guard_exit();
        if (pl_instance_codec_needs_init(s))
            reinitWhileAudio++;
    }
    pl_instance_request_stats(s, &after);
    pl_instance_state_get(s, &st1);

    pendingBeforeService  = pl_instance_pending_channels(s);
    activeBeforeService   = pl_instance_active_channels(s);

    /* Jetzt der Control-Thread: service() wendet den Wunsch an (Build). */
    pl_instance_service(s);
    {
        PL_RequestStats mid;
        pl_instance_request_stats(s, &mid);
        if (mid.channelApplies != before.channelApplies + 1)
            ok = 0;
    }

    /* Aktivierung braucht den Audio-Pfad (Swap) - bis dahin pending. */
    for (it = 0; it < 200 && pl_instance_pending_channels(s); ++it) {
        render_one(s, &b, in0, in1, o0, o1, REQ_BLOCK, 2);
        pl_instance_service(s);
    }
    activeAfter = pl_instance_active_channels(s);

    if (after.channelApplies != before.channelApplies)
        ok = 0;                          /* Audio-Thread hat nichts angewendet */
    if (after.engineApplies != before.engineApplies)
        ok = 0;
    if (after.modeApplies != before.modeApplies)
        ok = 0;
    if (st1.polyBuildCount != st0.polyBuildCount)
        ok = 0;
    if (reinitWhileAudio != 0)
        ok = 0;                          /* kein Codec-Reinit aus process() */
    if (pendingBeforeService != 1)
        ok = 0;
    if (activeBeforeService != 1)
        ok = 0;                          /* alte Kanalzahl bleibt aktiv */
    if (activeAfter != 2)
        ok = 0;

    if (pl_rt_guard_mechanism_available()
        && pl_rt_guard_violation_count() != 0)
        ok = 0;

    {
        char buf[300];
        snprintf(buf, sizeof(buf),
                 "process(nIn=2) bei aktiv=1: RT-Verstoesse=%d (Mechanismus=%d), "
                 "codec_reinit=%d, channelApplies %u->%u, pending=%d, "
                 "aktiv %d->%d",
                 pl_rt_guard_violation_count(),
                 pl_rt_guard_mechanism_available(), reinitWhileAudio,
                 before.channelApplies, after.channelApplies,
                 pendingBeforeService, activeBeforeService, activeAfter);
        report("R3", ok, buf);
    }
    pl_instance_destroy(&s);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/*          R4: alte Konfiguration bleibt aktiv (Latenz)              */
/* ------------------------------------------------------------------ */

static int test_r4(void)
{
    static float in0[REQ_N], in1[REQ_N], o0[REQ_N], o1[REQ_N];
    PL_ParamBlock b;
    PL_Instance* s;
    int latOld, latPending, latAfter, pendingAfterService, ok = 1, done;
    long nanBefore = g_naninf;

    block_defaults(&b);
    b.value[PL_PARAM_FFT_SIZE] = 2.0f;      /* Default 4096 */
    fill_noise(in0, REQ_N, REQ_SEED ^ 0x31u, 0.4f);
    fill_noise(in1, REQ_N, REQ_SEED ^ 0x32u, 0.3f);

    s = pl_instance_create();
    if (s == NULL)
        return report("R4", 0, "create() NULL");
    if (pl_instance_prepare(s, REQ_SR, REQ_BLOCK, 2, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return report("R4", 0, "prepare() != 0");
    }

    latOld = pl_instance_latency(s);
    if (latOld != pl_latency_samples(4096))
        ok = 0;

    /* Wunsch FFT 1024 - noch kein Umbau. */
    pl_instance_set_param(s, PL_PARAM_FFT_SIZE, 0.0);
    if (pl_instance_latency(s) != latOld)
        ok = 0;

    /* service() baut die neue Engine (pending), aktiviert sie aber nicht. */
    render_one(s, &b, in0, in1, o0, o1, REQ_BLOCK, 2);
    pl_instance_service(s);

    pendingAfterService = pl_instance_pending_engine(s);
    latPending = pl_instance_latency(s);
    if (pendingAfterService != 1)
        ok = 0;

    /* Nach der Aktivierung (Swap im Audio-Pfad) muss die neue Latenz gelten. */
    done = pump_until_idle(s, &b, in0, in1, o0, o1, 2, 2000);
    latAfter = pl_instance_latency(s);

    if (latPending != latOld)
        ok = 0;
    if (!done || latAfter != pl_latency_samples(1024))
        ok = 0;
    if (g_naninf != nanBefore)
        ok = 0;

    {
        char buf[260];
        snprintf(buf, sizeof(buf),
                 "latency alt=%d pending=%d neu=%d (erwartet %d/%d/%d), "
                 "pending_engine nach service=%d, done=%d",
                 latOld, latPending, latAfter,
                 pl_latency_samples(4096), pl_latency_samples(4096),
                 pl_latency_samples(1024), pendingAfterService, done);
        report("R4", ok, buf);
    }
    pl_instance_destroy(&s);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/*          R5: Kanalwechsel Mono -> Stereo -> Mono                   */
/* ------------------------------------------------------------------ */

/* Impuls-Szene (dryWet=0): Onset-Index des ersten hoerbaren Ausgangssamples. */
static int measure_dry_onset(PL_Instance* s, const PL_ParamBlock* b,
                             int nIn, int N, int block)
{
    static float in0[REQ_N], in1[REQ_N], o0[REQ_N], o1[REQ_N];
    int pos, i, onset = -1;

    memset(in0, 0, (size_t)N * sizeof(float));
    memset(in1, 0, (size_t)N * sizeof(float));
    memset(o0, 0, (size_t)N * sizeof(float));
    memset(o1, 0, (size_t)N * sizeof(float));
    in0[0] = 0.5f;

    for (pos = 0; pos < N; pos += block) {
        const int len = (pos + block <= N) ? block : (N - pos);
        render_one(s, b, in0 + pos, in1 + pos, o0 + pos, o1 + pos, len, nIn);
    }
    for (i = 0; i < N; i++) {
        if (fabs((double)o0[i]) > 1e-3 || fabs((double)o1[i]) > 1e-3) {
            onset = i;
            break;
        }
    }
    return onset;
}

static int test_r5(void)
{
    static float in0[REQ_N], in1[REQ_N], o0[REQ_N], o1[REQ_N];
    PL_ParamBlock b;
    PL_Instance* s;
    int pos, ok = 1, sawStereo = 0, sawMonoAgain = 0;
    double ratio, maxDelta, rms;
    long nanBefore = g_naninf;
    int onset, lat;

    block_defaults(&b);
    /* Stand nach WP-46 Schritt 4: Der Kanal-Umbau wird ueber den Codec-Pfad
     * (REFERENCE) geprueft, weil FREE und MIDI_MONO jetzt den Poly-Motor
     * nutzen. So bleibt der Codec (inkl. Dry-Latenz) unter Test. */
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
    b.value[PL_PARAM_DRY_WET] = 0.0f;       /* pure Dry -> reine Verzoegerung */
    b.value[PL_PARAM_GLIDE_MS] = 0.0f;
    fill_sine(in0, REQ_N, 220.0, 0.5f);
    memset(in1, 0, sizeof(in1));

    s = pl_instance_create();
    if (s == NULL)
        return report("R5", 0, "create() NULL");
    if (pl_instance_prepare(s, REQ_SR, REQ_BLOCK, 1, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return report("R5", 0, "prepare() != 0");
    }

    if (pl_instance_active_channels(s) != 1)
        ok = 0;

    memset(o0, 0, sizeof(o0));
    memset(o1, 0, sizeof(o1));

    for (pos = 0; pos < REQ_N; pos += REQ_BLOCK) {
        int nIn = 1;
        if (pos == 16 * REQ_BLOCK)
            pl_instance_request_channels(s, 2);
        if (pos == 40 * REQ_BLOCK)
            pl_instance_request_channels(s, 1);
        nIn = (pos >= 16 * REQ_BLOCK && pos < 40 * REQ_BLOCK) ? 2 : 1;

        render_one(s, &b, in0 + pos, in1 + pos, o0 + pos, o1 + pos,
                   REQ_BLOCK, nIn);

        /* Pruefschaerfe: der Audio-Pfad darf NICHTS am Codec umstellen -
         * weder ein Re-Init-Flag setzen noch die aktive Kanalzahl aendern. */
        if (pos == 16 * REQ_BLOCK) {
            if (pl_instance_codec_needs_init(s))
                ok = 0;
            if (pl_instance_pending_channels(s) != 1)
                ok = 0;
        }

        pl_instance_service(s);

        if (pos >= 24 * REQ_BLOCK && pos < 40 * REQ_BLOCK) {
            int i;
            if (pl_instance_active_channels(s) == 2)
                sawStereo = 1;
            /* Beide Kanaele tragen das (mono gespeiste) Dry-Signal. */
            for (i = pos; i < pos + REQ_BLOCK; ++i) {
                if (fabs((double)o0[i] - (double)o1[i]) > 1e-6) {
                    ok = 0;
                    break;
                }
            }
        }
    }

    if (pl_instance_active_channels(s) == 1)
        sawMonoAgain = 1;
    if (!sawMonoAgain)
        ok = 0;

    ratio = click_ratio(o0, 1, REQ_N, &maxDelta, &rms);
    if (ratio >= 0.5)
        ok = 0;
    if (g_naninf != nanBefore)
        ok = 0;

    /* Impuls-Szene in einer frischen Instanz: 1 -> 2, Onset == Latenz.
     * Die Aktivierung wird mit STILLE gepumpt, damit der Dry-Ring keine
     * Restinhalte aus der Vorszene enthaelt. */
    lat = -1;
    onset = -1;
    {
        static float zin0[REQ_BLOCK], zin1[REQ_BLOCK];
        static float zo0[REQ_BLOCK], zo1[REQ_BLOCK];
        PL_Instance* si = pl_instance_create();
        memset(zin0, 0, sizeof(zin0));
        memset(zin1, 0, sizeof(zin1));
        if (si != NULL) {
            if (pl_instance_prepare(si, REQ_SR, REQ_BLOCK, 1, 2, &b) == 0) {
                int it;
                pl_instance_request_channels(si, 2);
                for (it = 0; it < 2000 && pl_instance_pending_channels(si); ++it) {
                    render_one(si, &b, zin0, zin1, zo0, zo1, REQ_BLOCK, 2);
                    pl_instance_service(si);
                }
                lat = pl_instance_latency(si);
                onset = measure_dry_onset(si, &b, 2, 8192, REQ_BLOCK);
                if (onset != lat)
                    ok = 0;
            }
            pl_instance_destroy(&si);
        }
    }

    {
        char buf[300];
        snprintf(buf, sizeof(buf),
                 "1->2->1: stereo_aktiv=%d mono_wieder_aktiv=%d "
                 "click=%.3f (max=%.4f rms=%.4f, erlaubt <0.5), "
                 "dry_onset=%d==latency=%d, naninf=%ld",
                 sawStereo, sawMonoAgain, ratio, maxDelta, rms, onset, lat,
                 g_naninf - nanBefore);
        report("R5", ok, buf);
    }
    pl_instance_destroy(&s);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/*          R6: Determinismus (zwei Laeufe, gleicher Hash)            */
/* ------------------------------------------------------------------ */

static uint64_t deterministic_run(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    Wish last;
    uint64_t hash = 0;
    int ok = 0;

    block_defaults(&b);
    last.fftIdx = 2; last.osIdx = 0; last.channels = 2;
    last.voices = PL_MAX_VOICES; last.mode = PL_SRC_FREE;

    s = pl_instance_create();
    if (s == NULL)
        return 0;
    if (pl_instance_prepare(s, REQ_SR, REQ_BLOCK, 2, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return 0;
    }
    storm_run(s, &b, 60, &last, &hash, &ok);
    pl_instance_destroy(&s);
    return hash;
}

static int test_r6(void)
{
    const uint64_t h1 = deterministic_run();
    const uint64_t h2 = deterministic_run();
    const int ok = (h1 != 0 && h1 == h2);
    char buf[200];
    snprintf(buf, sizeof(buf), "zwei Laeufe derselben Sequenz: %016llx / %016llx",
             (unsigned long long)h1, (unsigned long long)h2);
    return report("R6", ok, buf);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("request_test (WP-33): SR=%d Hz, block=%d, Seed=0x%08X\n",
           REQ_SR, REQ_BLOCK, (unsigned)REQ_SEED);

    test_r1();
    test_r2();
    test_r3();
    test_r4();
    test_r5();
    test_r6();

    printf("request: %d Test(s) FAIL\n", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
