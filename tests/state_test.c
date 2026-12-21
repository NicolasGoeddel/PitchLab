/*
 * PitchLab - Zustandsschema-Test (WP-31 / Audit E P1.8a).
 *
 * Reines C11, host-neutral (pl_instance/pl_params), ohne JUCE.
 *
 *   S1  JSON-v2-Roundtrip verhaltensgleich: Instanz A konfigurieren, save,
 *       frische Instanz B load -> dieselbe deterministische Szene ergibt
 *       bit-identischen Hash; Ausgabe beginnt mit {"schemaVersion":2,...
 *   S2  Parameter wiederhergestellt: alle 103 Werte inkl. Choice-Indizes und
 *       pitchSource nach load identisch zu A (state_get); Fixed Stack (6).
 *   S3  Version: schemaVersion 0 / 99 -> PL_STATE_ERR_VERSION, B unveraendert.
 *   S4  Truncation/Corrupt: abgeschnittene JSON-Puffer -> TRUNCATED,
 *       NaN/nicht-numerische Parameterwerte -> CORRUPT; B bleibt unveraendert.
 *   S5  Vorwaerts-/Rueckwaertskompatibilitaet: unbekannte Top-Level- und
 *       Parameter-Schluessel werden uebersprungen; Teil-JSON fuellt fehlende
 *       Parameter mit Defaults; schemaVersion 1 migriert portamentoMode
 *       0/1/2 -> -1/150/501.
 *   S6  Legacy-Binary PLST v1: exakt 103, kuerzer (20, Rest Default), laenger
 *       (110, Extra sicher uebersprungen), Legacy-95 (harmonySlot9..16 = Off)
 *       laden OK; NaN, falsche Laenge und falsche Version scheitern sauber.
 *   S7  Magic: fremder Puffer -> PL_STATE_ERR_MAGIC.
 *   S8  Determinismus: save zweimal byte-identisch; gleiche Werte in
 *       verschiedenen Instanzen => gleiche Bytes; zu kleiner Puffer -> 0.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_instance.h"
#include "pl_params.h"

#define PL_SR        ( 48000 )
#define PL_MAXBLOCK  ( 1024 )
#define PL_N         ( 16384 )
#define PL_RBLOCK    ( 128 )
#define PL_SEED      ( 0x1BADB002u )
#define PL_PI        ( 3.14159265358979323846 )
/* JSON v2 mit 103 Parametern ist ca. 2.6 KB gross. */
#define PL_BUF       ( 8192 )

static int g_fail = 0;

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-6s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
    return ok;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

static uint64_t hash_floats(const float* a, int n)
{
    uint64_t h = 1469598103934665603ull;   /* FNV-1a 64 */
    const unsigned char* p = (const unsigned char*)a;
    int i;
    for (i = 0; i < n * (int)sizeof(float); ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

/* Deterministische Mono-Szene ueber die Instanz. Glide (configuration-time)
 * wird aus dem INSTANZ-Zustand genommen, nicht aus dem Block; der Halbton-
 * Sprung bei N/2 macht kleine Glide-Zeiten hoerbar anders. */
static uint64_t render_scene(PL_Instance* s, uint32_t seed)
{
    float* in = (float*)calloc((size_t)PL_N, sizeof(float));
    float* out = (float*)calloc((size_t)PL_N, sizeof(float));
    uint32_t rng = (seed != 0u) ? seed : 1u;
    int i, pos;
    uint64_t h;

    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        return 0u;
    }

    for (i = 0; i < PL_N; ++i) {
        const double t = (double)i / (double)PL_SR;
        double tone = 0.35 * sin(2.0 * PL_PI * 220.0 * t)
                    + 0.18 * sin(2.0 * PL_PI * 660.0 * t);
        uint32_t x = rng;
        x ^= x << 13; x ^= x >> 17; x ^= x << 5; rng = x;
        in[i] = (float)(tone + 0.05 * (((double)(x >> 8) / 8388608.0) - 1.0));
    }

    for (pos = 0; pos < PL_N; pos += PL_RBLOCK) {
        int len = PL_RBLOCK;
        PL_ParamBlock bb;
        const float* pin[1];
        float* pout[1];
        PL_MidiOutEvent oe[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;

        if (len > PL_N - pos)
            len = PL_N - pos;

        block_defaults(&bb);
        bb.value[PL_PARAM_PITCH_SEMITONES] = (pos < PL_N / 2) ? 0.0f : 12.0f;
        bb.value[PL_PARAM_DRY_WET] = 100.0f;

        pin[0] = in + pos;
        pout[0] = out + pos;
        pl_instance_begin_block(s, &bb);
        pl_instance_process(s, (const float* const*)pin, pout, 1, 1, len,
                            NULL, 0, oe, PL_INSTANCE_MAX_OUT_EVENTS, &no);
    }

    h = hash_floats(out, PL_N);
    free(in);
    free(out);
    return h;
}

static void snapshot_params(PL_Instance* s, float out[PL_PARAM_COUNT])
{
    PL_InstanceState st;
    memset(&st, 0, sizeof(st));
    pl_instance_state_get(s, &st);
    memcpy(out, st.param, sizeof(float) * PL_PARAM_COUNT);
}

static int params_equal(const float* a, const float* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i)
        if (memcmp(&a[i], &b[i], sizeof(float)) != 0)
            return 0;
    return 1;
}

/* --- kleine LE-Schreibhelfer fuer Legacy-PLST-v1-Bloecke ---------------- */

static void le16(unsigned char* p, unsigned v)
{
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
}

static void le32(unsigned char* p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
    p[2] = (unsigned char)((v >> 16) & 0xFFu);
    p[3] = (unsigned char)((v >> 24) & 0xFFu);
}

static size_t build_plst(unsigned char* buf, size_t cap,
                         unsigned nParams, const float* vals)
{
    const size_t payload = (size_t)nParams * 4u;
    const size_t total = 12u + 4u + payload;
    unsigned i;
    if (cap < total || nParams == 0u)
        return 0u;
    buf[0] = 'P'; buf[1] = 'L'; buf[2] = 'S'; buf[3] = 'T';
    le16(buf + 4, 1u);                 /* Formatversion 1 */
    le16(buf + 6, (unsigned)nParams);
    le32(buf + 8, (uint32_t)total);
    le16(buf + 12, 1u);                /* PL_REC_PARAMS */
    le16(buf + 14, (unsigned)payload);
    for (i = 0; i < nParams; ++i) {
        uint32_t bits;
        memcpy(&bits, &vals[i], sizeof(bits));
        le32(buf + 16u + (size_t)i * 4u, bits);
    }
    return total;
}

int main(void)
{
    PL_ParamBlock cfg;
    unsigned char blob[PL_BUF];
    size_t blobSize;
    PL_Instance* a;
    PL_Instance* b;

    printf("PitchLab Zustandsschema (WP-31 / JSON v2)\n");

    /* Gemeinsame Konfiguration fuer S1/S8: Glide 300 ms (Default 80), damit
     * die Wiederherstellung die Ausgabe messbar veraendert. */
    block_defaults(&cfg);
    cfg.value[PL_PARAM_GLIDE_MS] = 300.0f;

    /* ---------------- S1: Roundtrip verhaltensgleich ---------------- */
    {
        PL_ParamBlock def;
        uint64_t ha, hb;
        PL_StateResult r;
        static const char kPrefix[] = "{\"schemaVersion\":2,\"params\":{";

        a = pl_instance_create();
        block_defaults(&def);
        pl_instance_prepare(a, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);

        blobSize = pl_instance_state_save(a, blob, sizeof(blob));
        report("S1a", blobSize > 0, "save liefert eine Groesse > 0");

        report("S1d",
               blobSize > sizeof(kPrefix) - 1u
               && memcmp(blob, kPrefix, sizeof(kPrefix) - 1u) == 0,
               "save beginnt mit JSON v2 Praefix");

        b = pl_instance_create();
        pl_instance_prepare(b, PL_SR, PL_MAXBLOCK, 1, 1, &def); /* Defaults */
        r = pl_instance_state_load(b, blob, blobSize);
        report("S1b", r == PL_STATE_OK, "load == PL_STATE_OK");

        ha = render_scene(a, PL_SEED);
        hb = render_scene(b, PL_SEED);
        {
            char d[128];
            snprintf(d, sizeof(d), "hashA=%016llx hashB=%016llx",
                     (unsigned long long)ha, (unsigned long long)hb);
            report("S1c", ha == hb && ha != 0u, d);
        }

        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }

    /* ---------------- S2: Parameter wiederhergestellt ---------------- */
    {
        PL_ParamBlock def;
        float pa[PL_PARAM_COUNT], pb[PL_PARAM_COUNT];
        PL_InstanceState sa, sb;

        block_defaults(&cfg);
        cfg.value[PL_PARAM_PITCH_SEMITONES]    = -5.0f;
        cfg.value[PL_PARAM_FFT_SIZE]           = 1.0f;  /* 2048 */
        cfg.value[PL_PARAM_OVERSAMPLING]       = 1.0f;  /* 8 */
        cfg.value[PL_PARAM_A4]                 = 432.0f;
        cfg.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 60.0f;
        cfg.value[PL_PARAM_CONFIDENCE_GATE]    = 0.55f;
        cfg.value[PL_PARAM_PITCH_THRESHOLD]    = 0.20f;
        cfg.value[PL_PARAM_MIDI_OUT_ENABLED]   = 0.0f;
        cfg.value[PL_PARAM_BEND_RANGE]         = 7.0f;
        cfg.value[PL_PARAM_PITCH_SOURCE]       = 2.0f;  /* MIDI_MONO */
        cfg.value[PL_PARAM_PITCH_REFERENCE]    = 1.0f;
        cfg.value[PL_PARAM_GLIDE_MS]           = 123.0f;
        cfg.value[PL_PARAM_MAX_VOICES]         = 6.0f;
        cfg.value[PL_PARAM_VOICE_MIX]          = 2.0f;
        cfg.value[PL_PARAM_DRY_WET]            = 42.5f;
        cfg.value[PL_PARAM_SPREAD]             = 66.0f;
        cfg.value[PL_PARAM_VELOCITY_FLOOR]     = -30.0f;
        cfg.value[PL_PARAM_VELOCITY_CEILING]   = -3.0f;
        cfg.value[PL_PARAM_FORMANT_MODE]       = 1.0f;  /* bewahren */

        a = pl_instance_create();
        pl_instance_prepare(a, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);
        blobSize = pl_instance_state_save(a, blob, sizeof(blob));

        b = pl_instance_create();
        block_defaults(&def);
        pl_instance_prepare(b, PL_SR, PL_MAXBLOCK, 1, 1, &def);
        report("S2a", pl_instance_state_load(b, blob, blobSize) == PL_STATE_OK,
               "load == PL_STATE_OK");

        snapshot_params(a, pa);
        snapshot_params(b, pb);
        report("S2b", params_equal(pa, pb),
               "alle 103 Parameter bit-identisch");

        memset(&sa, 0, sizeof(sa));
        memset(&sb, 0, sizeof(sb));
        pl_instance_state_get(a, &sa);
        pl_instance_state_get(b, &sb);
        report("S2c",
               sa.source == sb.source && sb.source == 2
               && (int)(pb[PL_PARAM_FFT_SIZE] + 0.5f) == 1
               && (int)(pb[PL_PARAM_OVERSAMPLING] + 0.5f) == 1
               && (int)(pb[PL_PARAM_FORMANT_MODE] + 0.5f) == 1,
               "Choice-Indizes fft=1 os=1, pitchSource=2 und formantMode=1 "
               "wiederhergestellt");

        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }

    /* ---------------- S2d: Alle 7 Pitch-Modi inkl. Fixed Stack (6) ------ */
    {
        PL_Instance* a;
        PL_Instance* b;
        PL_ParamBlock cfg, def;
        float pb[PL_PARAM_COUNT];
        PL_InstanceState sb;
        unsigned char blob[PL_BUF];
        size_t blobSize;

        block_defaults(&cfg);
        cfg.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FIXED_STACK; /* 6 */
        a = pl_instance_create();
        pl_instance_prepare(a, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);
        blobSize = pl_instance_state_save(a, blob, sizeof(blob));

        b = pl_instance_create();
        block_defaults(&def);
        pl_instance_prepare(b, PL_SR, PL_MAXBLOCK, 1, 1, &def);
        memset(&sb, 0, sizeof(sb));
        {
            PL_StateResult r = pl_instance_state_load(b, blob, blobSize);
            snapshot_params(b, pb);
            pl_instance_state_get(b, &sb);
            report("S2d",
                   r == PL_STATE_OK
                   && sb.source == PL_SRC_FIXED_STACK
                   && (int)(pb[PL_PARAM_PITCH_SOURCE] + 0.5f) == PL_SRC_FIXED_STACK,
                   "Fixed Stack (pitchSource=6) ueberlebt save/load");
        }
        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }

    /* ---------------- S3: Version ---------------- */
    {
        PL_ParamBlock def;
        float before[PL_PARAM_COUNT], after[PL_PARAM_COUNT];
        static const char j0[]  = "{\"schemaVersion\":0,\"params\":{}}";
        static const char j99[] = "{\"schemaVersion\":99,\"params\":{}}";

        block_defaults(&cfg);   /* Glide 300 */
        a = pl_instance_create();
        pl_instance_prepare(a, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);
        blobSize = pl_instance_state_save(a, blob, sizeof(blob));

        b = pl_instance_create();
        block_defaults(&def);
        pl_instance_prepare(b, PL_SR, PL_MAXBLOCK, 1, 1, &def);
        snapshot_params(b, before);

        report("S3a",
               pl_instance_state_load(b, j0, sizeof(j0) - 1u)
                   == PL_STATE_ERR_VERSION,
               "schemaVersion 0 -> VERSION");
        report("S3b",
               pl_instance_state_load(b, j99, sizeof(j99) - 1u)
                   == PL_STATE_ERR_VERSION,
               "schemaVersion 99 -> VERSION");

        snapshot_params(b, after);
        report("S3c", params_equal(before, after), "B unveraendert");

        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }

    /* ---------------- S4: Truncation / Corrupt ---------------- */
    {
        PL_ParamBlock def;
        float before[PL_PARAM_COUNT], after[PL_PARAM_COUNT];
        int ok = 1;
        static const char badStr[] =
            "{\"schemaVersion\":2,\"params\":{\"pitchSemitones\":\"NaN\"}}";
        static const char badNum[] =
            "{\"schemaVersion\":2,\"params\":{\"pitchSemitones\":NaN}}";

        block_defaults(&cfg);
        cfg.value[PL_PARAM_GLIDE_MS] = 55.0f;
        a = pl_instance_create();
        pl_instance_prepare(a, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);
        blobSize = pl_instance_state_save(a, blob, sizeof(blob));

        b = pl_instance_create();
        block_defaults(&def);
        pl_instance_prepare(b, PL_SR, PL_MAXBLOCK, 1, 1, &def);
        snapshot_params(b, before);

        ok &= report("S4a", pl_instance_state_load(b, blob, 8u)
                            == PL_STATE_ERR_TRUNCATED, "n=8 -> TRUNCATED");
        ok &= report("S4b", pl_instance_state_load(b, blob, 50u)
                            == PL_STATE_ERR_TRUNCATED, "n=50 -> TRUNCATED");
        ok &= report("S4c", pl_instance_state_load(b, blob, blobSize - 1u)
                            == PL_STATE_ERR_TRUNCATED, "n-1 -> TRUNCATED");
        ok &= report("S4d",
                     pl_instance_state_load(b, badStr, sizeof(badStr) - 1u)
                         == PL_STATE_ERR_CORRUPT,
                     "String \"NaN\" als Parameterwert -> CORRUPT");
        ok &= report("S4e",
                     pl_instance_state_load(b, badNum, sizeof(badNum) - 1u)
                         == PL_STATE_ERR_CORRUPT,
                     "ungueltiger Zahlenwert NaN -> CORRUPT");

        snapshot_params(b, after);
        ok &= report("S4f", params_equal(before, after),
                     "B nach Fehlern unveraendert");
        (void)ok;

        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }

    /* ---------------- S5: Vorwaerts-/Rueckwaertskompatibilitaet ---------- */
    {
        PL_ParamBlock def;
        float pb[PL_PARAM_COUNT];
        PL_Instance* inst;
        static const char forwardJson[] =
            "{\"schemaVersion\":2,"
            "\"futureSection\":{\"a\":[1,2,true,null],\"s\":\"x\"},"
            "\"params\":{\"pitchSemitones\":7.5,"
            "\"futureParam96\":42.5,\"dryWet\":42.5}}";
        static const char partialJson[] =
            "{\"schemaVersion\":2,\"params\":{\"pitchSemitones\":7,"
            "\"fftSize\":3,\"dryWet\":42.5}}";
        static const char v1Porta0[] =
            "{\"schemaVersion\":1,\"params\":{\"portamentoMode\":0}}";
        static const char v1Porta1[] =
            "{\"schemaVersion\":1,\"params\":{\"portamentoMode\":1}}";
        static const char v1Porta2[] =
            "{\"schemaVersion\":1,\"params\":{\"portamentoMode\":2}}";

        block_defaults(&def);
        inst = pl_instance_create();
        pl_instance_prepare(inst, PL_SR, PL_MAXBLOCK, 1, 1, &def);

        report("S5a",
               pl_instance_state_load(inst, forwardJson,
                                      sizeof(forwardJson) - 1u)
                   == PL_STATE_OK,
               "unbekannter Top-Level-/Parameter-Schluessel -> OK");
        snapshot_params(inst, pb);
        report("S5b",
               fabsf(pb[PL_PARAM_PITCH_SEMITONES] - 7.5f) < 1e-5f
               && fabsf(pb[PL_PARAM_DRY_WET] - 42.5f) < 1e-5f
               && fabsf(pb[PL_PARAM_A4]
                        - (float)pl_params_at(PL_PARAM_A4)->def) < 1e-5f,
               "bekannte Parameter gesetzt, futureParam96 ignoriert");

        report("S5c",
               pl_instance_state_load(inst, partialJson,
                                      sizeof(partialJson) - 1u)
                   == PL_STATE_OK,
               "Teil-JSON mit 3 Parametern -> OK");
        snapshot_params(inst, pb);
        {
            int defaultsOk = 1;
            int i;
            for (i = 0; i < PL_PARAM_COUNT; ++i) {
                const PL_ParamDesc* d = pl_params_at(i);
                float want = (d != NULL) ? (float)d->def : 0.0f;
                if (i == PL_PARAM_PITCH_SEMITONES) want = 7.0f;
                else if (i == PL_PARAM_FFT_SIZE) want = 3.0f;
                else if (i == PL_PARAM_DRY_WET) want = 42.5f;
                if (fabsf(pb[i] - want) > 1e-5f)
                    defaultsOk = 0;
            }
            report("S5d", defaultsOk,
                   "fehlende 92 Parameter mit Deskriptor-Defaults gefuellt");
        }

        report("S5e",
               pl_instance_state_load(inst, v1Porta0, sizeof(v1Porta0) - 1u)
                   == PL_STATE_OK,
               "schemaVersion 1 portamentoMode 0 -> OK");
        snapshot_params(inst, pb);
        report("S5f", fabsf(pb[PL_PARAM_PORTAMENTO_MODE] + 1.0f) < 1e-5f,
               "v1 portamentoMode 0 -> -1 (Off)");

        report("S5g",
               pl_instance_state_load(inst, v1Porta1, sizeof(v1Porta1) - 1u)
                   == PL_STATE_OK,
               "schemaVersion 1 portamentoMode 1 -> OK");
        snapshot_params(inst, pb);
        report("S5h", fabsf(pb[PL_PARAM_PORTAMENTO_MODE] - 150.0f) < 1e-5f,
               "v1 portamentoMode 1 -> 150 (Legato)");

        report("S5i",
               pl_instance_state_load(inst, v1Porta2, sizeof(v1Porta2) - 1u)
                   == PL_STATE_OK,
               "schemaVersion 1 portamentoMode 2 -> OK");
        snapshot_params(inst, pb);
        report("S5j", fabsf(pb[PL_PARAM_PORTAMENTO_MODE] - 501.0f) < 1e-5f,
               "v1 portamentoMode 2 -> 501 (Always)");

        pl_instance_destroy(&inst);
    }

    /* ---------------- S6: Legacy-Binary PLST v1 ---------------- */
    {
        PL_ParamBlock def;
        PL_Instance* inst;
        unsigned char bin[PL_BUF];
        unsigned char bad[PL_BUF];
        size_t sz;
        float defaults95[PL_PARAM_COUNT];
        float vals110[110];
        float pb[PL_PARAM_COUNT];
        float before[PL_PARAM_COUNT], after[PL_PARAM_COUNT];
        int i;

        block_defaults(&def);
        for (i = 0; i < PL_PARAM_COUNT; ++i)
            defaults95[i] = def.value[i];
        defaults95[PL_PARAM_PITCH_SEMITONES] = -5.0f;
        defaults95[PL_PARAM_GLIDE_MS] = 123.0f;

        inst = pl_instance_create();
        pl_instance_prepare(inst, PL_SR, PL_MAXBLOCK, 1, 1, &def);

        /* (a) exakt PL_PARAM_COUNT (103) Parameter */
        sz = build_plst(bin, sizeof(bin), (unsigned)PL_PARAM_COUNT,
                        defaults95);
        report("S6a",
               sz > 0u && pl_instance_state_load(inst, bin, sz) == PL_STATE_OK,
               "PLST v1 mit exakt 103 Parametern -> OK");
        snapshot_params(inst, pb);
        report("S6b",
               params_equal(pb, defaults95),
               "PLST v1 exakt: alle 103 Werte wiederhergestellt");

        /* (a2) Legacy 95-Parameter-Blob (vor WP-116): die acht neuen
         * harmonySlot9..16 muessen auf 0.0 (Off) defaulten. */
        {
            float vals95[95];
            int legacyOk = 1;
            for (i = 0; i < 95; ++i)
                vals95[i] = def.value[i];
            vals95[PL_PARAM_PITCH_SEMITONES] = 2.0f;
            sz = build_plst(bin, sizeof(bin), 95u, vals95);
            report("S6k",
                   sz > 0u
                   && pl_instance_state_load(inst, bin, sz) == PL_STATE_OK,
                   "PLST v1 Legacy 95 Parameter -> OK");
            snapshot_params(inst, pb);
            if (fabsf(pb[PL_PARAM_PITCH_SEMITONES] - 2.0f) > 1e-6f)
                legacyOk = 0;
            for (i = (int)PL_PARAM_HARMONY_SLOT_9;
                 i <= (int)PL_PARAM_HARMONY_SLOT_16; ++i)
                if (pb[i] != 0.0f)
                    legacyOk = 0;
            report("S6l", legacyOk,
                   "PLST v1 95 Parameter: harmonySlot9..16 = 0.0 (Off)");
        }

        /* (b) kuerzer: nur 20 Parameter, Rest Default-Fill */
        {
            float vals20[20];
            for (i = 0; i < 20; ++i)
                vals20[i] = defaults95[i];
            vals20[PL_PARAM_PITCH_SEMITONES] = -5.0f;
            sz = build_plst(bin, sizeof(bin), 20u, vals20);
            report("S6c",
                   sz > 0u
                   && pl_instance_state_load(inst, bin, sz) == PL_STATE_OK,
                   "PLST v1 mit 20 Parametern -> OK");
            snapshot_params(inst, pb);
            report("S6d",
                   fabsf(pb[PL_PARAM_PITCH_SEMITONES] + 5.0f) < 1e-6f
                   && memcmp(&pb[20], &defaults95[20],
                             (size_t)(PL_PARAM_COUNT - 20) * sizeof(float)) == 0,
                   "PLST v1 kurz: Rest mit Deskriptor-Defaults gefuellt");
        }

        /* (c) laenger: 110 Parameter, Extra 15 sicher uebersprungen */
        for (i = 0; i < 110; ++i)
            vals110[i] = (i < PL_PARAM_COUNT) ? defaults95[i] : 999.0f;
        vals110[PL_PARAM_PITCH_SEMITONES] = 3.0f;
        sz = build_plst(bin, sizeof(bin), 110u, vals110);
        report("S6e",
               sz > 0u && pl_instance_state_load(inst, bin, sz) == PL_STATE_OK,
               "PLST v1 mit 110 Parametern -> OK");
        snapshot_params(inst, pb);
        report("S6f",
               fabsf(pb[PL_PARAM_PITCH_SEMITONES] - 3.0f) < 1e-6f
               && memcmp(&pb[1], &defaults95[1],
                         (size_t)(PL_PARAM_COUNT - 1) * sizeof(float)) == 0,
               "PLST v1 lang: Extra-Parameter ignoriert");

        /* Korrupte PLST v1-Bloecke muessen sauber scheitern. */
        snapshot_params(inst, before);

        /* NaN im ersten Parameter-Float */
        memcpy(bad, bin, sz);
        {
            /* bin enthaelt 110 Parameter; erster Float beginnt bei 16. */
            uint32_t nanBits;
            const float nanv = (float)NAN;
            memcpy(&nanBits, &nanv, sizeof(nanBits));
            le32(bad + 16u, nanBits);
            report("S6g",
                   pl_instance_state_load(inst, bad, sz)
                       == PL_STATE_ERR_CORRUPT,
                   "PLST v1 NaN -> CORRUPT");
        }
        /* Falsche Record-Laenge */
        memcpy(bad, bin, sz);
        le16(bad + 14u, 4u);
        report("S6h",
               pl_instance_state_load(inst, bad, sz) == PL_STATE_ERR_CORRUPT,
               "PLST v1 falsche Laenge -> CORRUPT");
        /* Falsche Formatversion */
        memcpy(bad, bin, sz);
        le16(bad + 4u, 2u);
        report("S6i",
               pl_instance_state_load(inst, bad, sz) == PL_STATE_ERR_VERSION,
               "PLST v1 falsche Version -> VERSION");

        snapshot_params(inst, after);
        report("S6j", params_equal(before, after),
               "Instanz nach korrupten PLST-Loads unveraendert");

        pl_instance_destroy(&inst);
    }

    /* ---------------- S7: Magic ---------------- */
    {
        unsigned char junk[32];
        PL_ParamBlock def;

        memset(junk, 0xAB, sizeof(junk));
        b = pl_instance_create();
        block_defaults(&def);
        pl_instance_prepare(b, PL_SR, PL_MAXBLOCK, 1, 1, &def);
        report("S7", pl_instance_state_load(b, junk, sizeof(junk))
                      == PL_STATE_ERR_MAGIC, "fremder Puffer -> MAGIC");
        pl_instance_destroy(&b);
    }

    /* ---------------- S8: Determinismus ---------------- */
    {
        unsigned char b1[PL_BUF], b2[PL_BUF];
        unsigned char c1[PL_BUF];
        size_t n1, n2, nc;
        PL_Instance* c;

        a = pl_instance_create();
        pl_instance_prepare(a, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);
        n1 = pl_instance_state_save(a, b1, sizeof(b1));
        n2 = pl_instance_state_save(a, b2, sizeof(b2));

        c = pl_instance_create();
        pl_instance_prepare(c, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);
        nc = pl_instance_state_save(c, c1, sizeof(c1));

        report("S8a", n1 > 0 && n1 == n2 && memcmp(b1, b2, n1) == 0,
               "save zweimal byte-identisch");
        report("S8b", n1 == nc && memcmp(b1, c1, n1) == 0,
               "gleiche Werte in anderer Instanz => gleiche Bytes");

        /* Kapazitaetsgrenze: kein Teil-Schreiben. */
        {
            unsigned char tiny[1];
            unsigned char keep = 0x5A;
            tiny[0] = keep;
            report("S8c", pl_instance_state_save(a, tiny, 1u) == 0
                          && tiny[0] == keep,
                   "zu kleiner Puffer -> 0, nichts geschrieben");
        }

        pl_instance_destroy(&a);
        pl_instance_destroy(&c);
    }

    printf("\n%s (%d Fehler)\n", (g_fail == 0) ? "ALLE PASS" : "FEHLER", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
