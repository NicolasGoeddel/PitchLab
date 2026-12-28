/*
 * PitchLab - Ueberlast, Extremwerte und Pflicht-Blockmatrix (WP-34).
 *
 * Reines C11. Prueft:
 *   O1  Erholung nach Ueberlast: Notensturm (hunderte Note-On/Off, teils
 *       >64 Events/Block), danach All-Notes-Off/Panik. Erwartung: Ausgabe wird
 *       EXAKT still (jedes Ausgangssample == 0.0f ueber N Bloecke), Bend auf
 *       Mitte (8192), pending == 0, keine NaN/Inf.
 *   O2  Deterministischer Event-Ueberlauf: >64 Eingangs-Events in einem Block
 *       erzeugen einen nachweisbaren, monotonen Verlustzaehler
 *       (pl_instance_dropped_events) und keine haengende Note.
 *   O3  Extremwerte im Eingang (Inf, NaN, 1e30, DC) im Mono-Pfad: Ausgabe
 *       endlich, danach Erholung ohne Re-Init (RMS wieder > 0). Zusaetzlich
 *       direkter pl_mix-Nachweis: NaN am Mix-Eingang wird gesaeubert
 *       (pl_mix_last_dry finit) - dieser Check ist die Pruefschaerfe-Sonde.
 *   O4  Pflicht-Blockmatrix 1, 33, 64, 127, 512, 1024 ueber pl_instance, mit
 *       und ohne Events: deterministischer Hash je Blockgroesse (zwei Laeufe
 *       bit-identisch), keine NaN/Inf, kein RT-Verstoss (Alloc/free/Lock).
 *
 * Fester Seed; keine Wanduhr, keine Schwellen-Toleranz ausser finit/0.
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <float.h>

#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>
#define OT_HAS_SSE 1
#else
#define OT_HAS_SSE 0
#endif

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_mix.h"
#include "pl_midi_types.h"
#include "pl_rt_guard.h"

#define OT_SR        ( 48000 )
#define OT_SEED      ( 0x1BADB002u )
#define OT_MAXBUF    ( 2048 )

static int g_failures = 0;

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_failures++;
    return ok ? 0 : 1;
}

static uint32_t g_rng;
static void rng_seed(uint32_t s) { g_rng = (s != 0u) ? s : 1u; }
static uint32_t rng_next(void)
{
    uint32_t x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_rng = x;
    return x;
}
static float rng_float(void)
{
    return ((float)(rng_next() >> 8) / 8388608.0f) - 1.0f;
}

static int all_finite(const float* a, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (!isfinite(a[i]))
            return 0;
    return 1;
}

static int all_zero(const float* a, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (a[i] != 0.0f)
            return 0;
    return 1;
}

static uint64_t hash_floats(const float* a, int n)
{
    uint64_t h = 1469598103934665603ull;
    const unsigned char* p = (const unsigned char*)a;
    int i;
    for (i = 0; i < n * (int)sizeof(float); i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

/* Erzeugt einen Parameterblock aus den Deskriptor-Defaults. */
static void default_params(PL_ParamBlock* pb)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        pb->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    pb->generation = 1;
}

static PL_Instance* make_inst(int block, int source, int dryWetPct,
                              PL_ParamBlock* pb)
{
    PL_Instance* inst = pl_instance_create();
    if (inst == NULL)
        return NULL;
    if (pb != NULL) {
        pb->value[PL_PARAM_PITCH_SOURCE] = (float)source;
        pb->value[PL_PARAM_DRY_WET] = (float)dryWetPct;
        pb->value[PL_PARAM_MAX_VOICES] = 8.0f;
    }
    if (pl_instance_prepare(inst, OT_SR, block, 1, 1, pb) != 0) {
        pl_instance_destroy(&inst);
        return NULL;
    }
    /* Wuensche (Modus/Stimmen) anwenden; zwei Service-Laeufe genuegen. */
    pl_instance_service(inst);
    pl_instance_service(inst);
    return inst;
}

/* ------------------------------------------------------------------------- */
/*                O1/O2: Notensturm, Verlustzaehler, Erholung                */
/* ------------------------------------------------------------------------- */

static void test_storm_recovery(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    const int block = 128;
    float in[OT_MAXBUF];
    float out[OT_MAXBUF];
    const float* inp[1];
    float* outp[1];
    PL_MidiInEvent evs[PL_INSTANCE_MAX_IN_EVENTS + 80] = {0};

    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int nOut = 0;
    int bi, i;
    unsigned long long dropped0, dropped1;
    int okSilence = 1, okFinite = 1, okBend = 1, okPending = 1;
    PL_UiState ui;
    PL_InstanceState st;

    default_params(&pb);
    inst = make_inst(block, PL_SRC_MIDI_POLY, 100, &pb);
    if (inst == NULL) {
        report("O1.setup", 0, "prepare fehlgeschlagen");
        return;
    }

    memset(in, 0, sizeof(in));
    inp[0] = in;
    outp[0] = out;

    dropped0 = pl_instance_dropped_events(inst, PL_EVENT_MIDI_IN);

    /* Sturm: in EINEM Block PL_INSTANCE_MAX_IN_EVENTS + 80 Note-On/Off-Events
     * (> capacity) -> definierter Ueberlauf. Zusaetzlich ueber weitere Bloecke
     * normale Noten. */
    for (bi = 0; bi < 4; bi++) {
        int n = 0;
        if (bi == 0) {
            for (i = 0; i < (PL_INSTANCE_MAX_IN_EVENTS + 80) / 2; i++) {
                evs[n].sampleOffset = (i * 2) % block;
                evs[n].type = PL_MIDIIN_NOTE_ON;
                evs[n].channel = 1;
                evs[n].note = 40 + (i % 40);
                evs[n].velocity = 100;
                evs[n].value = 0;
                n++;
                evs[n].sampleOffset = (i * 2 + 1) % block;
                evs[n].type = PL_MIDIIN_NOTE_OFF;
                evs[n].channel = 1;
                evs[n].note = 40 + (i % 40);
                evs[n].velocity = 0;
                evs[n].value = 0;
                n++;
            }
        } else {
            for (i = 0; i < 8; i++) {
                evs[n].sampleOffset = i;
                evs[n].type = PL_MIDIIN_NOTE_ON;
                evs[n].channel = 1;
                evs[n].note = 30 + i;
                evs[n].velocity = 90;
                evs[n].value = 0;
                n++;
            }
            evs[n].sampleOffset = block - 1;
            evs[n].type = PL_MIDIIN_PITCH_BEND;
            evs[n].channel = 1;
            evs[n].note = 0;
            evs[n].velocity = 0;
            evs[n].value = 14000;
            n++;
        }
        /* Block mit normalem Eingangssignal, damit Stimmen klingen. */
        for (i = 0; i < block; i++)
            in[i] = 0.3f * (float)sin(2.0 * 3.14159265358979 * 220.0
                                      * (double)(bi * block + i) / (double)OT_SR);
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, inp, outp, 1, 1, block, evs, n,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        if (!all_finite(out, block))
            okFinite = 0;
    }

    dropped1 = pl_instance_dropped_events(inst, PL_EVENT_MIDI_IN);

    /* Panik/All-Notes-Off anfordern und viele stille Bloecke rendern. */
    pl_instance_request_panic(inst);
    memset(in, 0, sizeof(in));
    for (bi = 0; bi < 300; bi++) {
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, inp, outp, 1, 1, block, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        if (!all_finite(out, block))
            okFinite = 0;
        if (bi >= 200 && !all_zero(out, block))
            okSilence = 0;
    }

    pl_instance_get_ui(inst, &ui);
    pl_instance_state_get(inst, &st);
    if (ui.bend14 != 8192)
        okBend = 0;
    if (st.reconfigurePending != 0)
        okPending = 0;

    {
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "Verlust MIDI_IN %llu -> %llu, still=%d, finit=%d",
                 dropped0, dropped1, okSilence, okFinite);
        report("O1.recover", okSilence && okFinite && okBend && okPending, buf);
    }
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "Verlustzaehler stieg: %llu > %llu",
                 dropped1, dropped0);
        report("O2.dropcount", dropped1 > dropped0, buf);
    }

    pl_instance_destroy(&inst);
}

/* ------------------------------------------------------------------------- */
/*                O3: Extremwerte (Inf/NaN/1e30/DC) + Erholung               */
/* ------------------------------------------------------------------------- */

static void test_extremes(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    const int block = 128;
    float in[OT_MAXBUF];
    float out[OT_MAXBUF];
    const float* inp[1];
    float* outp[1];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int nOut = 0;
    int bi, i;
    int okFinite = 1, okBound = 1;
    double rmsAfter = 0.0;
    const float extreme[4] = { INFINITY, NAN, 1.0e30f, 0.5f };

    default_params(&pb);
    /* FREE, 50 % Dry/Wet: der Dry-Anteil (roher Eingang) traegt bei, damit die
     * Mix-Eingangs-Saeuberung wirksam wird. */
    inst = make_inst(block, PL_SRC_FREE, 50, &pb);
    if (inst == NULL) {
        report("O3.setup", 0, "prepare fehlgeschlagen");
        return;
    }
    inp[0] = in;
    outp[0] = out;

    for (bi = 0; bi < 16; bi++) {
        const float v = extreme[bi % 4];
        for (i = 0; i < block; i++)
            in[i] = v;
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, inp, outp, 1, 1, block, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        if (!all_finite(out, block))
            okFinite = 0;
        for (i = 0; i < block; i++)
            if (fabsf(out[i]) > 1.0001f)
                okBound = 0;
    }

    /* Erholung ohne Re-Init: normales Signal. Die gemeldete Latenz (4224) muss
     * durchlaufen, daher genug Bloecke; RMS der letzten Blockausgabe muss > 0
     * sein (Erholung ohne Re-Init). */
    for (bi = 0; bi < 60; bi++) {
        for (i = 0; i < block; i++) {
            in[i] = 0.3f * (float)sin(2.0 * 3.14159265358979 * 330.0
                                      * (double)(bi * block + i) / (double)OT_SR);
        }
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, inp, outp, 1, 1, block, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        if (!all_finite(out, block))
            okFinite = 0;
        if (bi == 59) {
            int k;
            for (k = 0; k < block; k++)
                rmsAfter += (double)out[k] * (double)out[k];
            rmsAfter = sqrt(rmsAfter / (double)block);
        }
    }

    {
        char buf[192];
        snprintf(buf, sizeof(buf),
                 "finit=%d, |out|<=1=%d, RMS nach Erholung=%.6f",
                 okFinite, okBound, rmsAfter);
        report("O3.extremes", okFinite && okBound && rmsAfter > 1e-4, buf);
    }

    pl_instance_destroy(&inst);

    /* Direkter pl_mix-Nachweis (Pruefschaerfe-Sonde): NaN/Inf am Mix-Eingang
     * wird gesaeubert. pl_mix_last_dry ist der einzige Wert, der NICHT durch
     * den (konstruktiv stets finiten) Limiter laeuft - ohne die Saeuberung
     * waere er NaN. */
    {
        PL_Mix* m = pl_mix_create();
        int ok;
        if (m == NULL) {
            report("O3.mix", 0, "create fehlgeschlagen");
            return;
        }
        pl_mix_prepare(m, OT_SR, 1, 64, 0);
        pl_mix_set_dry_wet(m, 0.5f);
        pl_mix_push(m, NAN);
        pl_mix_tick(m, 1);
        ok = isfinite(pl_mix_last_dry(m));
        pl_mix_push(m, INFINITY);
        pl_mix_tick(m, 1);
        ok = ok && isfinite(pl_mix_last_dry(m));
        ok = ok && isfinite(pl_mix_mix_ch(m, 0, NAN));
        report("O3.mix", ok, "NaN/Inf am Mix-Eingang gesaeubert");
        pl_mix_destroy(&m);
    }
}

/* ------------------------------------------------------------------------- */
/*                O4: Pflicht-Blockmatrix mit/ohne Events                    */
/* ------------------------------------------------------------------------- */

/* Rendert nSamples ueber die Instanz und liefert den Hash der Ausgabe.
 * withEvents=1 injiziert deterministische Note-/Bend-Events (MIDI_MONO).
 * nSamples liegt mindestens bei Latenz + 8192, damit O4 echtes Audio und
 * nicht nur die Latenz-Stille hasht; outRms liefert den RMS des Ausgangs. */
static int render_hash(int block, int withEvents, uint64_t* outHash,
                       double* outRms)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    float in[OT_MAXBUF];
    float out[OT_MAXBUF];
    const float* inp[1];
    float* outp[1];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int nOut = 0;
    int nSamples;
    int pos = 0, bi = 0;
    uint64_t h = 1469598103934665603ull;
    int finite = 1;
    double sumSq = 0.0;
    long long sampleCount = 0;
    int src = withEvents ? PL_SRC_MIDI_MONO : PL_SRC_FREE;

    default_params(&pb);
    inst = make_inst(block, src, 50, &pb);
    if (inst == NULL)
        return 0;
    nSamples = pl_instance_latency(inst) + 8192;
    if (nSamples < 16384)
        nSamples = 16384;
    inp[0] = in;
    outp[0] = out;

    rng_seed(OT_SEED ^ (uint32_t)block ^ (withEvents ? 0x5555u : 0xAAA0u));

    while (pos < nSamples) {
        int n = (nSamples - pos < block) ? (nSamples - pos) : block;
        PL_MidiInEvent evs[3] = {0};

        int nev = 0;
        int i;

        for (i = 0; i < n; i++)
            in[i] = 0.4f * rng_float();

        if (withEvents) {
            if (bi % 16 == 0) {
                evs[nev].sampleOffset = 0;
                evs[nev].type = PL_MIDIIN_NOTE_ON;
                evs[nev].channel = 1;
                evs[nev].note = 48 + (bi / 16) % 12;
                evs[nev].velocity = 100;
                evs[nev].value = 0;
                nev++;
            } else if (bi % 16 == 8) {
                evs[nev].sampleOffset = 0;
                evs[nev].type = PL_MIDIIN_NOTE_OFF;
                evs[nev].channel = 1;
                evs[nev].note = 48 + (bi / 16) % 12;
                evs[nev].velocity = 0;
                evs[nev].value = 0;
                nev++;
            }
            if (bi % 4 == 2) {
                evs[nev].sampleOffset = n - 1;
                evs[nev].type = PL_MIDIIN_PITCH_BEND;
                evs[nev].channel = 1;
                evs[nev].note = 0;
                evs[nev].velocity = 0;
                evs[nev].value = 8192 + (int)((bi * 137) % 4000) - 2000;
                nev++;
            }
        }

        pl_rt_guard_enter("overload block");
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, inp, outp, 1, 1, n,
                            withEvents ? evs : NULL, nev,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        pl_rt_guard_exit();

        if (!all_finite(out, n))
            finite = 0;
        {
            int i;
            uint64_t bh = hash_floats(out, n);
            h ^= bh;
            h *= 1099511628211ull;
            for (i = 0; i < n; ++i) {
                sumSq += (double)out[i] * (double)out[i];
                sampleCount++;
            }
        }
        pos += n;
        bi++;
    }

    pl_instance_destroy(&inst);
    *outHash = h;
    if (outRms != NULL) {
        *outRms = (sampleCount > 0)
            ? sqrt(sumSq / (double)sampleCount) : 0.0;
    }
    return finite;
}

static void test_block_matrix(void)
{
    static const int blocks[] = { 1, 33, 64, 127, 512, 1024 };
    int nb = (int)(sizeof(blocks) / sizeof(blocks[0]));
    int b, mode;
    int allOk = 1;
    char buf[256];

    for (mode = 0; mode < 2; mode++) {
        for (b = 0; b < nb; b++) {
            uint64_t h1 = 0, h2 = 0;
            double rms1 = 0.0, rms2 = 0.0;
            int f1, f2;
            int audioOk;
            pl_rt_guard_reset();
            f1 = render_hash(blocks[b], mode, &h1, &rms1);
            f2 = render_hash(blocks[b], mode, &h2, &rms2);
            audioOk = (rms1 > 0.01 && rms2 > 0.01);
            snprintf(buf, sizeof(buf),
                     "%s block=%d hash=%016llx deterministisch=%d finit=%d"
                     " rms=%.4f",
                     mode ? "events" : "noevts", blocks[b],
                     (unsigned long long)h1, (h1 == h2), (f1 && f2), rms1);
            if (!(f1 && f2 && h1 == h2 && audioOk)) {
                allOk = 0;
                report("O4.matrix", 0, buf);
            } else {
                printf("  [PASS] O4   %s\n", buf);
            }
        }
    }

    /* RT-Guard: letzter Lauf darf keine Allokation/Lock im Block melden. */
    {
        int mech = pl_rt_guard_mechanism_available();
        int viol = pl_rt_guard_violation_count();
        snprintf(buf, sizeof(buf),
                 "RT-Verstoesse=%d (Mechanismus %s)", viol,
                 mech ? "aktiv" : "inaktiv/SKIP");
        report("O4.rtguard", mech ? (viol == 0) : 1, buf);
        if (mech && viol != 0)
            allOk = 0;
    }

    report("O4.matrix_all", allOk, "alle Blockgroessen deterministisch/finit");
}

/* ------------------------------------------------------------------------- */
/*        O5: Block-Chunking und NaN-State-Load der Instanz (Paket A)        */
/* ------------------------------------------------------------------------- */

static void test_chunk_and_state_nan(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    const int block = 256;
    const int nSamples = 2048;
    float in[OT_MAXBUF];
    float out[OT_MAXBUF];
    const float* inp[1];
    float* outp[1];
    PL_MidiInEvent evs[3] = {0};

    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int nOut = 0;
    int i;
    int ok;

    default_params(&pb);
    inst = make_inst(block, PL_SRC_MIDI_POLY, 100, &pb);
    if (inst == NULL) {
        report("O5.setup", 0, "prepare fehlgeschlagen");
        return;
    }

    for (i = 0; i < nSamples; ++i)
        in[i] = 0.3f * (float)sin(2.0 * 3.14159265358979 * 220.0
                                  * (double)i / (double)OT_SR);
    memset(out, 0, sizeof(out));
    inp[0] = in;
    outp[0] = out;

    evs[0].sampleOffset = 0;
    evs[0].type = PL_MIDIIN_NOTE_ON;
    evs[0].channel = 1;
    evs[0].note = 60;
    evs[0].velocity = 100;
    evs[0].value = 0;

    evs[1].sampleOffset = 1500;
    evs[1].type = PL_MIDIIN_NOTE_ON;
    evs[1].channel = 1;
    evs[1].note = 64;
    evs[1].velocity = 96;
    evs[1].value = 0;

    evs[2].sampleOffset = 2047;
    evs[2].type = PL_MIDIIN_NOTE_OFF;
    evs[2].channel = 1;
    evs[2].note = 60;
    evs[2].velocity = 0;
    evs[2].value = 0;

    pl_instance_begin_block(inst, &pb);
    pl_instance_process(inst, inp, outp, 1, 1, nSamples, evs, 3,
                        oev, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
    ok = all_finite(out, nSamples);
    report("O5.chunk", ok,
           "nSamples=2048 bei maxBlock=256: endlich, kein OOB (ASan/UBSan)");

    pl_instance_destroy(&inst);

    /* Korruptes JSON-Value im State-Blob (Audit E / P1.8a): ein gueltig
     * gespeicherter JSON-Zustand wird an einem Zahlenwert beschaedigt und muss
     * sauber als CORRUPT abgelehnt werden. */
    {
        PL_Instance* a = pl_instance_create();
        PL_Instance* b = pl_instance_create();
        unsigned char blob[8192];
        size_t sz;
        const char* const needle = "\"pitchSemitones\":";
        const size_t nl = strlen(needle);
        size_t i;
        int found = -1;

        default_params(&pb);
        pl_instance_prepare(a, OT_SR, 128, 1, 1, &pb);
        sz = pl_instance_state_save(a, blob, sizeof(blob));
        if (sz > nl) {
            for (i = 0; i + nl < sz; ++i) {
                if (memcmp(blob + i, needle, nl) == 0) {
                    found = (int)(i + nl);
                    break;
                }
            }
        }
        if (found >= 0)
            blob[found] = (unsigned char)'x';   /* kaputter JSON-Wert */

        default_params(&pb);
        pl_instance_prepare(b, OT_SR, 128, 1, 1, &pb);
        ok = (sz > 0u && found >= 0
              && pl_instance_state_load(b, blob, sz) == PL_STATE_ERR_CORRUPT);
        report("O5.state_corrupt", ok,
               "kaputter JSON-Wert -> PL_STATE_ERR_CORRUPT");

        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }
}

/* ------------------------------------------------------------------------- */
/*        O6: Subnormal-/Denormal-Injektion ueber alle 5 Pitch-Motoren       */
/* ------------------------------------------------------------------------- */

static void test_subnormals(void)
{
    static const char* const kMotorNames[5] = {"PhaseVocoder", "PSOLA", "PitchSyncFFT", "WSOLA",
                                               "MultiResFFT"};
    const int block = 128;
    const int warmupBlocks = 4;
    const int subBlocks = 12;
    const int zeroBlocks = 16;
    const int recoverBlocks = 8;
    int motor;
    int allOk = 1;
#if OT_HAS_SSE
    unsigned int savedCsr = _mm_getcsr();
    /* Clear FTZ (0x8000) and DAZ (0x0040) so software denormal clamps are
     * genuinely exercised even when the host/OS enabled them. */
    _mm_setcsr(savedCsr & ~(0x8000u | 0x0040u));
#endif

    for (motor = 0; motor < 5; ++motor) {
        PL_ParamBlock pb;
        PL_Instance* inst;
        float in[128];
        float outL[128];
        float outR[128];
        const float* inp[2];
        float* outp[2];
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int nOut = 0;
        int b, i;
        int nonFinite = 0;
        int subnormalOut = 0;
        double recEnergy = 0.0;
        int recCount = 0;
        double recRms;
        long samplePos = 0;
        int viol = 0;
        int mech = pl_rt_guard_mechanism_available();
        int ok;
        char buf[192];

        default_params(&pb);
        pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
        pb.value[PL_PARAM_PITCH_SEMITONES] = 5.0f;
        pb.value[PL_PARAM_DRY_WET] = 50.0f;
        pb.value[PL_PARAM_ENGINE_MOTOR] = (float)motor;
        pb.value[PL_PARAM_MAX_VOICES] = 4.0f;

        inst = pl_instance_create();
        if (inst == NULL || pl_instance_prepare(inst, OT_SR, block, 1, 2, &pb) != 0) {
            if (inst != NULL) pl_instance_destroy(&inst);
            snprintf(buf, sizeof(buf), "motor=%d (%s) prepare fehlgeschlagen", motor,
                     kMotorNames[motor]);
            report("O6.subnormals", 0, buf);
            allOk = 0;
            continue;
        }
        pl_instance_service(inst);
        pl_instance_service(inst);

        inp[0] = in;
        inp[1] = NULL;
        outp[0] = outL;
        outp[1] = outR;

        pl_rt_guard_reset();
        /* 1. Warmup: normal 220 Hz sine */
        for (b = 0; b < warmupBlocks; ++b) {
            for (i = 0; i < block; ++i, ++samplePos)
                in[i] = 0.3f * (float)sin(2.0 * 3.14159265358979 * 220.0 * (double)samplePos /
                                          (double)OT_SR);
            memset(outL, 0, sizeof(outL));
            memset(outR, 0, sizeof(outR));
            pl_rt_guard_enter("O6.subnormals");
            pl_instance_begin_block(inst, &pb);
            pl_instance_process(inst, inp, outp, 1, 2, block, NULL, 0, oev,
                                PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
            pl_rt_guard_exit();
            for (i = 0; i < block; ++i) {
                if (!isfinite(outL[i]) || !isfinite(outR[i])) nonFinite++;
                if (fpclassify(outL[i]) == FP_SUBNORMAL || fpclassify(outR[i]) == FP_SUBNORMAL)
                    subnormalOut++;
            }
        }

        /* 2. Subnormal injection: alternating +-1e-40 and +-FLT_TRUE_MIN */
        for (b = 0; b < subBlocks; ++b) {
            volatile float sub = 1.0e-40f;
            volatile float tmin = FLT_TRUE_MIN;
            for (i = 0; i < block; ++i) {
                switch (i & 3) {
                case 0:
                    in[i] = sub;
                    break;
                case 1:
                    in[i] = -sub;
                    break;
                case 2:
                    in[i] = tmin;
                    break;
                default:
                    in[i] = -tmin;
                    break;
                }
            }
            memset(outL, 0, sizeof(outL));
            memset(outR, 0, sizeof(outR));
            pl_rt_guard_enter("O6.subnormals");
            pl_instance_begin_block(inst, &pb);
            pl_instance_process(inst, inp, outp, 1, 2, block, NULL, 0, oev,
                                PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
            pl_rt_guard_exit();
            for (i = 0; i < block; ++i) {
                if (!isfinite(outL[i]) || !isfinite(outR[i])) nonFinite++;
                if (fpclassify(outL[i]) == FP_SUBNORMAL || fpclassify(outR[i]) == FP_SUBNORMAL)
                    subnormalOut++;
            }
        }

        /* 3. Exact silence to exercise decay tails into subnormal range */
        memset(in, 0, sizeof(in));
        for (b = 0; b < zeroBlocks; ++b) {
            memset(outL, 0, sizeof(outL));
            memset(outR, 0, sizeof(outR));
            pl_rt_guard_enter("O6.subnormals");
            pl_instance_begin_block(inst, &pb);
            pl_instance_process(inst, inp, outp, 1, 2, block, NULL, 0, oev,
                                PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
            pl_rt_guard_exit();
            for (i = 0; i < block; ++i) {
                if (!isfinite(outL[i]) || !isfinite(outR[i])) nonFinite++;
                if (fpclassify(outL[i]) == FP_SUBNORMAL || fpclassify(outR[i]) == FP_SUBNORMAL)
                    subnormalOut++;
            }
        }

        /* 4. Recovery: feed normal 220 Hz sine past the engine's reported
         * latency so we measure the post-subnormal signal, not warmup. */
        {
            const int lat = pl_instance_latency(inst);
            const int totalRecover = (lat > 0 ? (lat + block - 1) / block : 0) + recoverBlocks;
            for (b = 0; b < totalRecover; ++b) {
                for (i = 0; i < block; ++i, ++samplePos)
                    in[i] = 0.3f * (float)sin(2.0 * 3.14159265358979 * 220.0 * (double)samplePos /
                                              (double)OT_SR);
                memset(outL, 0, sizeof(outL));
                memset(outR, 0, sizeof(outR));
                pl_rt_guard_enter("O6.subnormals");
                pl_instance_begin_block(inst, &pb);
                pl_instance_process(inst, inp, outp, 1, 2, block, NULL, 0, oev,
                                    PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
                pl_rt_guard_exit();
                for (i = 0; i < block; ++i) {
                    if (!isfinite(outL[i]) || !isfinite(outR[i])) nonFinite++;
                    if (fpclassify(outL[i]) == FP_SUBNORMAL || fpclassify(outR[i]) == FP_SUBNORMAL)
                        subnormalOut++;
                    if (b >= totalRecover - recoverBlocks) {
                        recEnergy +=
                            (double)outL[i] * (double)outL[i] + (double)outR[i] * (double)outR[i];
                        recCount += 2;
                    }
                }
            }
        }

        viol = pl_rt_guard_violation_count();
        recRms = sqrt(recEnergy / (double)(recCount > 0 ? recCount : 1));
        ok = (nonFinite == 0 && subnormalOut == 0 && recRms > 1e-3 && (!mech || viol == 0));
        if (!ok) allOk = 0;
        snprintf(buf, sizeof(buf), "motor=%d (%s): nonFinite=%d subnormal=%d recRMS=%.4f rtViol=%d",
                 motor, kMotorNames[motor], nonFinite, subnormalOut, recRms, viol);
        report("O6.subnormals", ok, buf);

        pl_instance_destroy(&inst);
    }

#if OT_HAS_SSE
    _mm_setcsr(savedCsr);
#endif
    report("O6.all", allOk, "alle 5 Motoren subnormal-frei und erholt");
}

/* ------------------------------------------------------------------------- */

int main(void)
{
    printf("PitchLab Ueberlast-/Grenzwerttest (WP-34)\n");
    printf("Blockmatrix 1/33/64/127/512/1024, Seed 0x%08X\n", OT_SEED);

    test_storm_recovery();
    test_extremes();
    test_block_matrix();
    test_chunk_and_state_nan();
    test_subnormals();

    printf("\n");
    if (g_failures == 0) {
        printf("ERGEBNIS: PASS (alle Ueberlast-/Grenzwertpruefungen gruen)\n");
        return 0;
    }
    printf("ERGEBNIS: FAIL (%d Pruefungen fehlgeschlagen)\n", g_failures);
    return 1;
}
