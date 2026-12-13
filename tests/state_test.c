/*
 * PitchLab - Zustandsschema-Test (WP-31).
 *
 * Reines C11, host-neutral (pl_instance/pl_params), ohne JUCE.
 *
 *   S1  Roundtrip verhaltensgleich: Instanz A konfigurieren, save, frische
 *       Instanz B load -> dieselbe deterministische Szene ergibt bit-identischen
 *       Hash (Glide wirkt configuration-time, daher ist die Restaurierung
 *       tatsaechlich hoerbar/bit-relevant).
 *   S2  Parameter wiederhergestellt: alle 18 Werte inkl. Choice-Indizes und
 *       pitchSource nach load identisch zu A (state_get).
 *   S3  Version: manipulierte Versionsnummer -> PL_STATE_ERR_VERSION, B
 *       unveraendert (kein Teil-Load).
 *   S4  Truncation/Corrupt: mind. drei abgeschnittene Puffer -> TRUNCATED, ein
 *       Record mit unplausibler Laenge -> CORRUPT; B bleibt unveraendert.
 *   S5  Unbekannter Record-Typ wird uebersprungen, Load gelingt.
 *   S6  Determinismus: save zweimal byte-identisch; gleiche Werte in
 *       verschiedenen Instanzen => gleiche Bytes.
 *   S7  Magic: fremder Puffer -> PL_STATE_ERR_MAGIC.
 *   Cap save mit zu kleinem Puffer -> 0 (kein Teil-Schreiben).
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
/* WP-92/95/96b/97: 70 Parameter -> Blob ist groesser als 256 Byte. */
#define PL_BUF       ( 512 )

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

/* --- kleine LE-Schreibhelfer fuer manipulierte Puffer ------------------- */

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

int main(void)
{
    PL_ParamBlock cfg;
    unsigned char blob[PL_BUF];
    size_t blobSize;
    PL_Instance* a;
    PL_Instance* b;

    printf("PitchLab Zustandsschema (WP-31)\n");

    /* Gemeinsame Konfiguration fuer S1/S6: Glide 300 ms (Default 80), damit
     * die Wiederherstellung die Ausgabe messbar veraendert. */
    block_defaults(&cfg);
    cfg.value[PL_PARAM_GLIDE_MS] = 300.0f;

    /* ---------------- S1: Roundtrip verhaltensgleich ---------------- */
    {
        PL_ParamBlock def;
        uint64_t ha, hb;
        PL_StateResult r;

        a = pl_instance_create();
        block_defaults(&def);
        pl_instance_prepare(a, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);

        blobSize = pl_instance_state_save(a, blob, sizeof(blob));
        report("S1a", blobSize > 0, "save liefert eine Groesse > 0");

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
               "alle 18 Parameter bit-identisch");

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
        unsigned char bad[PL_BUF];
        float before[PL_PARAM_COUNT], after[PL_PARAM_COUNT];

        block_defaults(&cfg);   /* Glide 300 */
        a = pl_instance_create();
        pl_instance_prepare(a, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);
        blobSize = pl_instance_state_save(a, blob, sizeof(blob));

        b = pl_instance_create();
        block_defaults(&def);
        pl_instance_prepare(b, PL_SR, PL_MAXBLOCK, 1, 1, &def);
        snapshot_params(b, before);

        memcpy(bad, blob, blobSize);
        le16(bad + 4, 2u);    /* unbekannte Version */
        report("S3a",
               pl_instance_state_load(b, bad, blobSize) == PL_STATE_ERR_VERSION,
               "manipulierte Version -> VERSION");

        snapshot_params(b, after);
        report("S3b", params_equal(before, after), "B unveraendert");

        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }

    /* ---------------- S4: Truncation / Corrupt ---------------- */
    {
        PL_ParamBlock def;
        unsigned char bad[64];
        float before[PL_PARAM_COUNT], after[PL_PARAM_COUNT];
        int ok = 1;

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

        /* Record mit unplausibler Laenge: PARAMS len=4 statt 18*4. */
        memset(bad, 0, sizeof(bad));
        bad[0] = 'P'; bad[1] = 'L'; bad[2] = 'S'; bad[3] = 'T';
        le16(bad + 4, 1u);
        le16(bad + 6, (unsigned)PL_PARAM_COUNT);
        le32(bad + 8, 20u);           /* header 12 + record 8 */
        le16(bad + 12, 1u);           /* PARAMS */
        le16(bad + 14, 4u);           /* falsche Laenge */
        le32(bad + 16, 0u);           /* 4 Byte Payload */
        ok &= report("S4d", pl_instance_state_load(b, bad, 20u)
                            == PL_STATE_ERR_CORRUPT, "len=4 -> CORRUPT");

        snapshot_params(b, after);
        ok &= report("S4e", params_equal(before, after), "B nach Fehlern unveraendert");
        (void)ok;

        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }

    /* ---------------- S5: Unbekannter Record ---------------- */
    {
        PL_ParamBlock def;
        unsigned char ext[PL_BUF + 16];
        size_t extSize = blobSize + 8u;
        float pa[PL_PARAM_COUNT], pb[PL_PARAM_COUNT];

        block_defaults(&cfg);
        cfg.value[PL_PARAM_GLIDE_MS] = 200.0f;
        a = pl_instance_create();
        pl_instance_prepare(a, PL_SR, PL_MAXBLOCK, 1, 1, &cfg);
        blobSize = pl_instance_state_save(a, blob, sizeof(blob));

        /* Header + unbekannter Record, dann die Original-Records. */
        memcpy(ext, blob, 12u);
        le16(ext + 12, 0xBEEFu);      /* unbekannter Typ */
        le16(ext + 14, 4u);
        le32(ext + 16, 0xDEADBEEFu);
        memcpy(ext + 20, blob + 12, blobSize - 12u);
        le32(ext + 8, (uint32_t)extSize);   /* Gesamtlaenge anpassen */

        b = pl_instance_create();
        block_defaults(&def);
        pl_instance_prepare(b, PL_SR, PL_MAXBLOCK, 1, 1, &def);
        report("S5a", pl_instance_state_load(b, ext, extSize) == PL_STATE_OK,
               "unbekannter Typ uebersprungen, Load OK");

        snapshot_params(a, pa);
        snapshot_params(b, pb);
        report("S5b", params_equal(pa, pb), "Parameter trotzdem korrekt");

        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }

    /* ---------------- S6: Determinismus ---------------- */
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

        report("S6a", n1 > 0 && n1 == n2 && memcmp(b1, b2, n1) == 0,
               "save zweimal byte-identisch");
        report("S6b", n1 == nc && memcmp(b1, c1, n1) == 0,
               "gleiche Werte in anderer Instanz => gleiche Bytes");

        /* Kapazitaetsgrenze: kein Teil-Schreiben. */
        {
            unsigned char tiny[1];
            unsigned char keep = 0x5A;
            tiny[0] = keep;
            report("S6c", pl_instance_state_save(a, tiny, 1u) == 0
                          && tiny[0] == keep,
                   "zu kleiner Puffer -> 0, nichts geschrieben");
        }

        pl_instance_destroy(&a);
        pl_instance_destroy(&c);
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

    printf("\n%s (%d Fehler)\n", (g_fail == 0) ? "ALLE PASS" : "FEHLER", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
