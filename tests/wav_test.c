/*
 * PitchLab - WP-75: Test fuer den minimalen WAV-Parser (tools/pl_wav.c).
 *
 * Erzeugt alle WAV-Varianten im Test (kein Binaer-Fixture im Repo) und prueft
 * Formatannahme, Mono-Mischung, Skalierung und jeden Ablehnungs-Grundcode.
 *
 * Aufruf: pl_wav_test <arbeitsverzeichnis>
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_wav.h"

static int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("[FAIL] %s\n", msg); g_fail++; } \
    else { printf("[ OK ] %s\n", msg); } \
} while (0)

static void put16(unsigned char* b, size_t off, unsigned int v)
{
    b[off + 0] = (unsigned char)(v & 0xFF);
    b[off + 1] = (unsigned char)((v >> 8) & 0xFF);
}

static void put32(unsigned char* b, size_t off, unsigned long v)
{
    b[off + 0] = (unsigned char)(v & 0xFF);
    b[off + 1] = (unsigned char)((v >> 8) & 0xFF);
    b[off + 2] = (unsigned char)((v >> 16) & 0xFF);
    b[off + 3] = (unsigned char)((v >> 24) & 0xFF);
}

static void put_tag(unsigned char* b, size_t off, const char* tag)
{
    memcpy(b + off, tag, 4);
}

/* Schreibt RIFF/WAVE mit fmt (16 Byte) + data. dataBytes Nutzbytes werden
 * vom Aufrufer ab Offset 44 geschrieben. `declared` erlaubt eine absichtlich
 * zu grosse data-Groesse (Truncation-Test). Rueckgabe: Dateilaenge. */
static size_t build_wav(unsigned char* b, int channels, int sr, int bits,
                        int fmtCode, size_t dataBytes, size_t declared)
{
    size_t dataOff = 44;
    size_t total = dataOff + dataBytes;

    put_tag(b, 0, "RIFF");
    put32(b, 4, (unsigned long)(total - 8));
    put_tag(b, 8, "WAVE");
    put_tag(b, 12, "fmt ");
    put32(b, 16, 16);
    put16(b, 20, (unsigned int)fmtCode);
    put16(b, 22, (unsigned int)channels);
    put32(b, 24, (unsigned long)sr);
    put32(b, 28, (unsigned long)(sr * channels * (bits / 8)));
    put16(b, 32, (unsigned int)(channels * (bits / 8)));
    put16(b, 34, (unsigned int)bits);
    put_tag(b, 36, "data");
    put32(b, 40, (unsigned long)declared);
    return total;
}

static int write_file(const char* path, const unsigned char* b, size_t n)
{
    FILE* f = fopen(path, "wb");
    if (f == NULL)
        return 0;
    if (fwrite(b, 1, n, f) != n) {
        fclose(f);
        return 0;
    }
    fclose(f);
    return 1;
}

static void path_join(char* dst, size_t cap, const char* dir, const char* name)
{
    snprintf(dst, cap, "%s/%s", dir, name);
}

int main(int argc, char** argv)
{
    const char* dir = (argc > 1) ? argv[1] : ".";
    unsigned char b[8192];
    char path[4096];
    PlWav w;
    PlWavStatus st;
    size_t n, i;

    /* ---- 1) Mono 16-Bit ------------------------------------------------ */
    n = build_wav(b, 1, 48000, 16, 1, 4 * 2, 4 * 2);
    for (i = 0; i < 4; ++i) {
        int v = (i % 2 == 0) ? 16384 : -16384;   /* +-0.5 */
        put16(b, 44 + 2 * i, (unsigned int)(v & 0xFFFF));
    }
    path_join(path, sizeof(path), dir, "wav_mono16.wav");
    CHECK(write_file(path, b, n), "mono16 geschrieben");
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_OK, "mono16 geladen");
    CHECK(w.frames == 4 && w.channels == 1 && w.sampleRate == 48000
          && w.bitsPerSample == 16 && !w.isFloat, "mono16 Metadaten");
    CHECK(fabs((double)w.samples[0] - 0.5) < 1e-3, "mono16 +0.5");
    CHECK(fabs((double)w.samples[1] + 0.5) < 1e-3, "mono16 -0.5");
    pl_wav_free(&w);

    /* ---- 2) Stereo 16-Bit -> 0.5*(L+R) -------------------------------- */
    n = build_wav(b, 2, 48000, 16, 1, 3 * 4, 3 * 4);
    for (i = 0; i < 3; ++i) {
        put16(b, 44 + 4 * i + 0, 1000);
        put16(b, 44 + 4 * i + 2, 3000);
    }
    path_join(path, sizeof(path), dir, "wav_stereo16.wav");
    CHECK(write_file(path, b, n), "stereo16 geschrieben");
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_OK && w.frames == 3 && w.channels == 2,
          "stereo16 geladen");
    CHECK(fabs((double)w.samples[0] - (2000.0 / 32768.0)) < 1e-6,
          "stereo16 Mono-Mischung 0.5*(L+R)");
    pl_wav_free(&w);

    /* ---- 3) 24-Bit vorzeichenbehaftet --------------------------------- */
    n = build_wav(b, 1, 48000, 24, 1, 2 * 3, 2 * 3);
    /* +0.5 = 0x400000, -0.5 = 0xC00000 */
    b[44] = 0x00; b[45] = 0x00; b[46] = 0x40;
    b[47] = 0x00; b[48] = 0x00; b[49] = 0xC0;
    path_join(path, sizeof(path), dir, "wav_24.wav");
    CHECK(write_file(path, b, n), "24bit geschrieben");
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_OK && w.bitsPerSample == 24, "24bit geladen");
    CHECK(fabs((double)w.samples[0] - 0.5) < 1e-5, "24bit +0.5");
    CHECK(fabs((double)w.samples[1] + 0.5) < 1e-5, "24bit -0.5 (Vorzeichen)");
    pl_wav_free(&w);

    /* ---- 4) 32-Bit Float ---------------------------------------------- */
    n = build_wav(b, 1, 48000, 32, 3, 2 * 4, 2 * 4);
    {
        float f0 = 0.25f, f1 = -0.75f;
        memcpy(b + 44, &f0, 4);
        memcpy(b + 48, &f1, 4);
    }
    path_join(path, sizeof(path), dir, "wav_float32.wav");
    CHECK(write_file(path, b, n), "float32 geschrieben");
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_OK && w.isFloat && w.bitsPerSample == 32,
          "float32 geladen");
    CHECK(fabs((double)w.samples[0] - 0.25) < 1e-6, "float32 0.25");
    CHECK(fabs((double)w.samples[1] + 0.75) < 1e-6, "float32 -0.75");
    pl_wav_free(&w);

    /* ---- 5) SR_MISMATCH ------------------------------------------------ */
    n = build_wav(b, 1, 44100, 16, 1, 2, 2);
    path_join(path, sizeof(path), dir, "wav_44100.wav");
    write_file(path, b, n);
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_ERR_SR_MISMATCH, "44100 -> SR_MISMATCH");

    /* ---- 6) NOT_PCM (8 Bit) ------------------------------------------- */
    n = build_wav(b, 1, 48000, 8, 1, 2, 2);
    path_join(path, sizeof(path), dir, "wav_8bit.wav");
    write_file(path, b, n);
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_ERR_NOT_PCM, "8bit -> NOT_PCM");

    /* ---- 7) CHANNELS (3) ---------------------------------------------- */
    n = build_wav(b, 3, 48000, 16, 1, 3 * 2, 3 * 2);
    path_join(path, sizeof(path), dir, "wav_3ch.wav");
    write_file(path, b, n);
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_ERR_CHANNELS, "3 Kanaele -> CHANNELS");

    /* ---- 8) EMPTY ------------------------------------------------------ */
    n = build_wav(b, 1, 48000, 16, 1, 0, 0);
    path_join(path, sizeof(path), dir, "wav_empty.wav");
    write_file(path, b, n);
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_ERR_EMPTY, "keine Samples -> EMPTY");

    /* ---- 9) TRUNCATED (Header behauptet mehr als die Datei hat) ------- */
    n = build_wav(b, 1, 48000, 16, 1, 10, 1000);
    path_join(path, sizeof(path), dir, "wav_trunc.wav");
    write_file(path, b, n);
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_ERR_TRUNCATED, "zu kurz -> TRUNCATED");

    /* ---- 10) NOT_RIFF -------------------------------------------------- */
    memset(b, 0x42, 64);
    path_join(path, sizeof(path), dir, "wav_notriff.bin");
    write_file(path, b, 64);
    st = pl_wav_load_mono(path, 48000, &w);
    CHECK(st == PL_WAV_ERR_NOT_RIFF, "kein RIFF -> NOT_RIFF");

    /* ---- 11) OPEN ------------------------------------------------------ */
    st = pl_wav_load_mono("gibt_es_nicht_12345.wav", 48000, &w);
    CHECK(st == PL_WAV_ERR_OPEN, "fehlende Datei -> OPEN");

    /* Grundcodes sind stabil */
    CHECK(strcmp(pl_wav_status_code(PL_WAV_ERR_SR_MISMATCH), "SR_MISMATCH") == 0,
          "Grundcode SR_MISMATCH");
    CHECK(strcmp(pl_wav_status_code(PL_WAV_ERR_NOT_PCM), "NOT_PCM") == 0,
          "Grundcode NOT_PCM");

    if (g_fail == 0) {
        printf("wav_test: alle Pruefungen bestanden\n");
        return 0;
    }
    printf("wav_test: %d Fehler\n", g_fail);
    return 1;
}
