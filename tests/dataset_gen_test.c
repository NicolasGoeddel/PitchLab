/*
 * PitchLab - WP-75: End-to-End-Test fuer tools/pl_dataset_gen (--dry-run).
 *
 * Erzeugt im Test eine WAV (Sinus, 16 Bit, mono, 48 kHz), schreibt eine
 * --list-Datei und ruft das Werkzeug als Prozess auf. Geprueft werden:
 *   - gueltige Datei: Exitcode 0, Metadatenzeile mit status=OK/frames=
 *   - Mischliste (gueltig + ungueltig): Exitcode 2 (Teilausfall)
 *   - nur ungueltig: Exitcode 4 (keine verwertbare Datei)
 *   - Determinismus: zwei Laeufe liefern byte-identische Ausgabe
 *
 * Aufruf: pl_dataset_gen_test <pfad-zu-pl_dataset_gen> <arbeitsverzeichnis>
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

/* Path-Puffer sind grosszuegig; GCC warnt sonst konservativ ueber moegliche
 * Truncation bei snprintf mit unbekannt langen Verzeichnisnamen. */
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wformat-truncation"
#endif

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

static int write_sine_wav(const char* path, int frames)
{
    unsigned char* b;
    size_t total = 44 + (size_t)frames * 2;
    size_t i;
    FILE* f;

    b = (unsigned char*)calloc(total, 1);
    if (b == NULL)
        return 0;
    memcpy(b + 0, "RIFF", 4);
    put32(b, 4, (unsigned long)(total - 8));
    memcpy(b + 8, "WAVE", 4);
    memcpy(b + 12, "fmt ", 4);
    put32(b, 16, 16);
    put16(b, 20, 1);            /* PCM */
    put16(b, 22, 1);            /* mono */
    put32(b, 24, 48000);
    put32(b, 28, 48000 * 2);
    put16(b, 32, 2);
    put16(b, 34, 16);
    memcpy(b + 36, "data", 4);
    put32(b, 40, (unsigned long)(frames * 2));
    for (i = 0; i < (size_t)frames; ++i) {
        double s = 0.3 * (double)((i * 37) % 100 - 50) / 50.0;
        int v = (int)(s * 32767.0);
        put16(b, 44 + i * 2, (unsigned int)(v & 0xFFFF));
    }
    f = fopen(path, "wb");
    if (f == NULL) {
        free(b);
        return 0;
    }
    if (fwrite(b, 1, total, f) != total) {
        fclose(f);
        free(b);
        return 0;
    }
    fclose(f);
    free(b);
    return 1;
}

static int write_text(const char* path, const char* text)
{
    FILE* f = fopen(path, "w");
    if (f == NULL)
        return 0;
    fputs(text, f);
    fclose(f);
    return 1;
}

/* Fuehrt das Werkzeug aus, leitet stdout+stderr nach `log` um, liefert
 * Exitcode (oder -1 bei Systemfehler). */
static int run_tool(const char* tool, const char* args, const char* log)
{
    char cmd[8192];
    int rc;
    snprintf(cmd, sizeof(cmd), "\"%s\" %s > \"%s\" 2>&1", tool, args, log);
    rc = system(cmd);
    if (rc == -1)
        return -1;
    if (WIFEXITED(rc))
        return WEXITSTATUS(rc);
    return -1;
}

static int file_contains(const char* path, const char* needle)
{
    FILE* f = fopen(path, "r");
    char buf[8192];
    size_t got;
    int found = 0;
    if (f == NULL)
        return 0;
    got = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[got] = '\0';
    found = (strstr(buf, needle) != NULL);
    return found;
}

static int files_equal(const char* a, const char* b)
{
    FILE* fa = fopen(a, "rb");
    FILE* fb = fopen(b, "rb");
    int eq = 1;
    if (fa == NULL || fb == NULL) {
        if (fa) fclose(fa);
        if (fb) fclose(fb);
        return 0;
    }
    for (;;) {
        int ca = fgetc(fa);
        int cb = fgetc(fb);
        if (ca != cb) { eq = 0; break; }
        if (ca == EOF) break;
    }
    fclose(fa);
    fclose(fb);
    return eq;
}

int main(int argc, char** argv)
{
    const char* tool;
    const char* dir;
    char wav[4096], list1[4096], list2[4096], list3[4096];
    char log1[4096], log2[4096], log3[4096], log4[4096], argbuf[4096];
    int rc;

    if (argc < 3) {
        fprintf(stderr, "Aufruf: %s <tool> <workdir>\n", argv[0]);
        return 2;
    }
    tool = argv[1];
    dir = argv[2];

    snprintf(wav, sizeof(wav), "%s/gen_sine.wav", dir);
    snprintf(list1, sizeof(list1), "%s/gen_list1.txt", dir);
    snprintf(list2, sizeof(list2), "%s/gen_list2.txt", dir);
    snprintf(list3, sizeof(list3), "%s/gen_list3.txt", dir);
    snprintf(log1, sizeof(log1), "%s/gen_log1.txt", dir);
    snprintf(log2, sizeof(log2), "%s/gen_log2.txt", dir);
    snprintf(log3, sizeof(log3), "%s/gen_log3.txt", dir);
    snprintf(log4, sizeof(log4), "%s/gen_log4.txt", dir);

    CHECK(write_sine_wav(wav, 4800), "Test-WAV (Sinus) erzeugt");

    /* 1) gueltig: Exit 0, Metadaten */
    write_text(list1, wav);
    snprintf(argbuf, sizeof(argbuf),
             "--list \"%s\" --dry-run --limit 1 --stats", list1);
    rc = run_tool(tool, argbuf, log1);
    CHECK(rc == 0, "gueltige Datei -> Exit 0");
    CHECK(file_contains(log1, "status=OK"), "Metadaten enthalten status=OK");
    CHECK(file_contains(log1, "frames=4800"), "Metadaten enthalten frames=4800");
    CHECK(file_contains(log1, "sr=48000"), "Metadaten enthalten sr=48000");

    /* 2) Determinismus: zwei identische Laeufe -> byte-gleiche Ausgabe */
    rc = run_tool(tool, argbuf, log2);
    CHECK(rc == 0 && files_equal(log1, log2),
          "zwei Laeufe byte-identisch (Determinismus)");

    /* 3) Mischliste: gueltig + ungueltig -> Exit 2 (Teilausfall) */
    snprintf(argbuf, sizeof(argbuf),
             "%s\n%s/does_not_exist.wav\n", wav, dir);
    write_text(list2, argbuf);
    snprintf(argbuf, sizeof(argbuf),
             "--list \"%s\" --dry-run --stats", list2);
    rc = run_tool(tool, argbuf, log3);
    CHECK(rc == 2, "gueltig + fehlend -> Exit 2 (Teilausfall)");

    /* 4) nur ungueltig -> Exit 4 (keine verwertbare Datei) */
    snprintf(argbuf, sizeof(argbuf), "%s/does_not_exist.wav\n", dir);
    write_text(list3, argbuf);
    snprintf(argbuf, sizeof(argbuf),
             "--list \"%s\" --dry-run --stats", list3);
    rc = run_tool(tool, argbuf, log4);
    CHECK(rc == 4, "nur fehlend -> Exit 4 (keine verwertbare Datei)");

    if (g_fail == 0) {
        printf("dataset_gen_test: alle Pruefungen bestanden\n");
        return 0;
    }
    printf("dataset_gen_test: %d Fehler\n", g_fail);
    return 1;
}
