/*
 * PitchLab - WP-75: End-to-End-Test fuer tools/pl_dataset_gen.
 *
 * Modi:
 *   pl_dataset_gen_test <tool> <workdir>            -> Dry-Run-Tests
 *   pl_dataset_gen_test <tool> <workdir> extract    -> Extraktions-/Golden-Tests
 *
 * Dry-Run:
 *   - gueltige Datei: Exitcode 0, Metadatenzeile mit status=OK/frames=
 *   - Mischliste (gueltig + ungueltig): Exitcode 2 (Teilausfall)
 *   - nur ungueltig: Exitcode 4 (keine verwertbare Datei)
 *   - Determinismus: zwei Laeufe byte-identisch
 *
 * Extraktion (reine Ist-Werte):
 *   - stimmhaftes Testsignal (Saegezahn mit zwei Formanten), kleine Config
 *   - Exitcode 0, CSV-Kopf v0.3 vorhanden, Datenzeilen > 0, mind. eine
 *     status=ok; bei ok liegen alle k in -1..1 und f0 im Suchbereich
 *   - Determinismus: zwei Laeufe byte-identische CSV
 *   - Golden-Vergleich mit Toleranz (Spalte datei ausgenommen, da buildpfad-
 *     abhaengig). Regenerierung nur explizit: PL_UPDATE_BASELINES=1
 *
 * Die Golden-Datei liegt unter tests/baseline/dataset_golden.csv.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/wait.h>

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wformat-truncation"
#endif

#ifndef PL_DATASET_GOLDEN
#define PL_DATASET_GOLDEN "dataset_golden.csv"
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

static int write_wav_header(unsigned char* b, int frames, int sampleRate)
{
    size_t total = 44 + (size_t)frames * 2;
    memcpy(b + 0, "RIFF", 4);
    put32(b, 4, (unsigned long)(total - 8));
    memcpy(b + 8, "WAVE", 4);
    memcpy(b + 12, "fmt ", 4);
    put32(b, 16, 16);
    put16(b, 20, 1);
    put16(b, 22, 1);
    put32(b, 24, (unsigned long)sampleRate);
    put32(b, 28, (unsigned long)(sampleRate * 2));
    put16(b, 32, 2);
    put16(b, 34, 16);
    memcpy(b + 36, "data", 4);
    put32(b, 40, (unsigned long)(frames * 2));
    return (int)total;
}

static int write_bytes(const char* path, unsigned char* b, size_t total)
{
    FILE* f = fopen(path, "wb");
    if (f == NULL)
        return 0;
    if (fwrite(b, 1, total, f) != total) {
        fclose(f);
        return 0;
    }
    fclose(f);
    return 1;
}

/* Unregelmaessiges (aber deterministisches) Signal fuer die Dry-Tests. */
static int write_sine_wav(const char* path, int frames)
{
    unsigned char* b;
    size_t total = 44 + (size_t)frames * 2;
    size_t i;
    int rc;

    b = (unsigned char*)calloc(total, 1);
    if (b == NULL)
        return 0;
    write_wav_header(b, frames, 48000);
    for (i = 0; i < (size_t)frames; ++i) {
        double s = 0.3 * (double)((i * 37) % 100 - 50) / 50.0;
        int v = (int)(s * 32767.0);
        put16(b, 44 + i * 2, (unsigned int)(v & 0xFFFF));
    }
    rc = write_bytes(path, b, total);
    free(b);
    return rc;
}

/* Stimmhaftes Testsignal: Saegezahn (Harmonische 1/k) mit zwei Formanten
 * (600 Hz und 1500 Hz). Deterministisch, ohne RNG - Voraussetzung fuer eine
 * reproduzierbare Golden-Datei. */
static int write_vocal_wav(const char* path, int frames, double f0,
                           int sampleRate)
{
    unsigned char* b;
    size_t total = 44 + (size_t)frames * 2;
    int n, k;
    double g[400];
    int rc;

    b = (unsigned char*)calloc(total, 1);
    if (b == NULL)
        return 0;
    write_wav_header(b, frames, sampleRate);
    for (k = 1; k * f0 < 8000.0 && k < 400; ++k) {
        double fk = k * f0;
        double a1 = exp(-pow((fk - 600.0) / 160.0, 2.0));
        double a2 = 0.7 * exp(-pow((fk - 1500.0) / 220.0, 2.0));
        g[k] = a1 + a2 + 0.05;
    }
    for (n = 0; n < frames; ++n) {
        double t = (double)n;
        double s = 0.0;
        int v;
        for (k = 1; k * f0 < 8000.0 && k < 400; ++k)
            s += g[k] * sin(2.0 * 3.14159265358979323846 * k * f0 * t
                           / (double)sampleRate);
        s *= 0.10;
        v = (int)(s * 32767.0);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        put16(b, 44 + (size_t)n * 2, (unsigned int)(v & 0xFFFF));
    }
    rc = write_bytes(path, b, total);
    free(b);
    return rc;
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

/* ---- CSV-Hilfen -------------------------------------------------------- */
static int split_fields(char* line, char** fields, int maxFields)
{
    int n = 0;
    char* p = line;
    while (n < maxFields) {
        char* c;
        fields[n++] = p;
        c = strchr(p, ',');
        if (c == NULL)
            break;
        *c = '\0';
        p = c + 1;
    }
    return n;
}

static int num_close(const char* a, const char* b)
{
    double da, db, dif, scale;
    if (strcmp(a, "nan") == 0 || strcmp(b, "nan") == 0)
        return strcmp(a, b) == 0;
    da = atof(a);
    db = atof(b);
    dif = fabs(da - db);
    scale = fmax(1.0, fmax(fabs(da), fabs(db)));
    return dif <= 1e-3 + 1e-3 * scale;
}

/* Vergleicht zwei CSV-Dateien ab Spalte 1 (Spalte 0 = Dateipfad, build-
 * abhaengig). Kommentar-/Headerzeilen exakt, Zahlen mit Toleranz, status
 * exakt. Rueckgabe 1 = gleich. */
static int csv_compare(const char* got, const char* gold)
{
    FILE* fa = fopen(got, "r");
    FILE* fb = fopen(gold, "r");
    char la[8192], lb[8192];
    int lineNo = 0;
    int ok = 1;

    if (fa == NULL || fb == NULL) {
        if (fa) fclose(fa);
        if (fb) fclose(fb);
        return 0;
    }
    for (;;) {
        char* ra = fgets(la, sizeof(la), fa);
        char* rb = fgets(lb, sizeof(lb), fb);
        lineNo++;
        if (ra == NULL && rb == NULL)
            break;
        if (ra == NULL || rb == NULL) {
            ok = 0;
            printf("  CSV: Zeilenzahl weicht ab (Zeile %d)\n", lineNo);
            break;
        }
        {
            size_t na = strlen(la);
            size_t nb = strlen(lb);
            while (na > 0 && (la[na - 1] == '\n' || la[na - 1] == '\r')) la[--na] = 0;
            while (nb > 0 && (lb[nb - 1] == '\n' || lb[nb - 1] == '\r')) lb[--nb] = 0;
        }
        if (la[0] == '#' || la[0] == 'd') {
            /* Kommentar oder Spaltenkopf ("datei,..."): exakt */
            if (strcmp(la, lb) != 0) {
                printf("  CSV: Kopf weicht ab (Zeile %d)\n  got:  %s\n  gold: %s\n",
                       lineNo, la, lb);
                ok = 0;
                break;
            }
        } else {
            char* fa_fields[64];
            char* fb_fields[64];
            int na = split_fields(la, fa_fields, 64);
            int nb = split_fields(lb, fb_fields, 64);
            int i;
            if (na != nb) {
                printf("  CSV: Spaltenzahl weicht ab (Zeile %d)\n", lineNo);
                ok = 0;
                break;
            }
            for (i = 1; i < na; ++i) {
                if (i == na - 1) {
                    if (strcmp(fa_fields[i], fb_fields[i]) != 0) {
                        printf("  CSV: status weicht ab (Zeile %d): %s != %s\n",
                               lineNo, fa_fields[i], fb_fields[i]);
                        ok = 0;
                    }
                } else if (!num_close(fa_fields[i], fb_fields[i])) {
                    printf("  CSV: Zahl weicht ab (Zeile %d, Spalte %d): "
                           "%.9g != %.9g\n", lineNo, i,
                           atof(fa_fields[i]), atof(fb_fields[i]));
                    ok = 0;
                }
                if (!ok)
                    break;
            }
            if (!ok)
                break;
        }
    }
    fclose(fa);
    fclose(fb);
    return ok;
}

/* Fester Platzhalter fuer die Dateinamens-Spalte der Golden-Datei. Der echte
 * Pfad haengt vom Build-Verzeichnis ab und gehoert nicht in eine reproduzierbare
 * Referenz. */
#define GOLDEN_PATH_PLACEHOLDER "SAMPLE"

/* Schreibt die Golden-Datei neu und ersetzt in jeder Datenzeile die erste
 * Spalte (Dateipfad) durch den festen Platzhalter. Kommentar- und
 * Spaltenkopfzeilen bleiben unveraendert. So haengt die Referenzdatei nicht
 * vom Build-Verzeichnis ab. */
static int csv_write_golden(const char* from, const char* to)
{
    FILE* fi = fopen(from, "r");
    FILE* fo;
    char line[8192];
    if (fi == NULL)
        return 0;
    fo = fopen(to, "wb");
    if (fo == NULL) { fclose(fi); return 0; }
    while (fgets(line, sizeof(line), fi) != NULL) {
        if (line[0] != '#' && strncmp(line, "datei,", 6) != 0) {
            char* c = strchr(line, ',');
            if (c != NULL) {
                fputs(GOLDEN_PATH_PLACEHOLDER, fo);
                fputs(c, fo);
                continue;
            }
        }
        fputs(line, fo);
    }
    fclose(fi);
    fclose(fo);
    return 1;
}

static int count_data_lines(const char* path)
{
    FILE* f = fopen(path, "r");
    char line[8192];
    int headerSeen = 0, data = 0;
    if (f == NULL)
        return -1;
    while (fgets(line, sizeof(line), f) != NULL) {
        if (line[0] == '#')
            continue;
        if (!headerSeen) { headerSeen = 1; continue; }  /* Spaltenkopf */
        data++;
    }
    fclose(f);
    return data;
}

/* Liest die sr-Spalte (Feld 1) der ersten Datenzeile; -1 wenn keine. */
static int csv_first_sr(const char* path)
{
    FILE* f = fopen(path, "r");
    char line[8192];
    int headerSeen = 0;
    int sr = -1;
    if (f == NULL)
        return -1;
    while (fgets(line, sizeof(line), f) != NULL) {
        if (line[0] == '#')
            continue;
        if (!headerSeen) { headerSeen = 1; continue; }
        {
            char* fields[64];
            int nf = split_fields(line, fields, 64);
            if (nf >= 2)
                sr = atoi(fields[1]);
        }
        break;
    }
    fclose(f);
    return sr;
}

/* Prueft: mindestens eine status=ok-Zeile, bei ok alle k in -1..1 und f0 im
 * Suchbereich des Detektors (25..1200 Hz). Spaltenlayout:
 * datei,sr,frame,pos,f0,conf,rms,k1..kN,status. */
static int check_extract_csv(const char* path, int coefficients, int* nOk)
{
    FILE* f = fopen(path, "r");
    char line[8192];
    int headerSeen = 0;
    int ok = 1;
    *nOk = 0;
    if (f == NULL)
        return 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        char* fields[64];
        int nf, j;
        size_t ll;
        if (line[0] == '#')
            continue;
        if (!headerSeen) { headerSeen = 1; continue; }
        ll = strlen(line);
        while (ll > 0 && (line[ll - 1] == '\n' || line[ll - 1] == '\r'))
            line[--ll] = '\0';
        nf = split_fields(line, fields, 64);
        if (nf < 8)
            continue;
        if (strcmp(fields[nf - 1], "ok") == 0) {
            double f0v = atof(fields[4]);
            (*nOk)++;
            if (nf < 8 + coefficients) {
                printf("  zu wenige Spalten in ok-Zeile: %d\n", nf);
                ok = 0;
                continue;
            }
            if (!(f0v >= 20.0 && f0v <= 1250.0)) {
                printf("  f0 ausserhalb 20..1250 Hz: %.3f\n", f0v);
                ok = 0;
            }
            for (j = 0; j < coefficients; ++j) {
                const char* kv = fields[7 + j];
                double v;
                if (strcmp(kv, "nan") == 0) {
                    printf("  k%d ist nan in ok-Zeile\n", j + 1);
                    ok = 0;
                    break;
                }
                v = atof(kv);
                if (!(v >= -1.0 && v <= 1.0)) {
                    printf("  k%d ausserhalb -1..1: %s\n", j + 1, kv);
                    ok = 0;
                    break;
                }
            }
        }
    }
    fclose(f);
    return ok;
}

/* ---- Testmodi ---------------------------------------------------------- */
static void run_dry_tests(const char* tool, const char* dir)
{
    char wav[4096], list1[4096], list2[4096], list3[4096];
    char log1[4096], log2[4096], log3[4096], log4[4096], argbuf[4096];
    int rc;

    snprintf(wav, sizeof(wav), "%s/gen_sine.wav", dir);
    snprintf(list1, sizeof(list1), "%s/gen_list1.txt", dir);
    snprintf(list2, sizeof(list2), "%s/gen_list2.txt", dir);
    snprintf(list3, sizeof(list3), "%s/gen_list3.txt", dir);
    snprintf(log1, sizeof(log1), "%s/gen_log1.txt", dir);
    snprintf(log2, sizeof(log2), "%s/gen_log2.txt", dir);
    snprintf(log3, sizeof(log3), "%s/gen_log3.txt", dir);
    snprintf(log4, sizeof(log4), "%s/gen_log4.txt", dir);

    CHECK(write_sine_wav(wav, 4800), "Test-WAV (Sinus) erzeugt");

    write_text(list1, wav);
    snprintf(argbuf, sizeof(argbuf),
             "--list \"%s\" --dry-run --limit 1 --stats", list1);
    rc = run_tool(tool, argbuf, log1);
    CHECK(rc == 0, "gueltige Datei -> Exit 0");
    CHECK(file_contains(log1, "status=OK"), "Metadaten enthalten status=OK");
    CHECK(file_contains(log1, "frames=4800"), "Metadaten enthalten frames=4800");
    CHECK(file_contains(log1, "sr=48000"), "Metadaten enthalten sr=48000");

    rc = run_tool(tool, argbuf, log2);
    CHECK(rc == 0 && files_equal(log1, log2),
          "zwei Laeufe byte-identisch (Determinismus, dry)");

    snprintf(argbuf, sizeof(argbuf),
             "%s\n%s/does_not_exist.wav\n", wav, dir);
    write_text(list2, argbuf);
    snprintf(argbuf, sizeof(argbuf),
             "--list \"%s\" --dry-run --stats", list2);
    rc = run_tool(tool, argbuf, log3);
    CHECK(rc == 2, "gueltig + fehlend -> Exit 2 (Teilausfall)");

    snprintf(argbuf, sizeof(argbuf), "%s/does_not_exist.wav\n", dir);
    write_text(list3, argbuf);
    snprintf(argbuf, sizeof(argbuf),
             "--list \"%s\" --dry-run --stats", list3);
    rc = run_tool(tool, argbuf, log4);
    CHECK(rc == 4, "nur fehlend -> Exit 4 (keine verwertbare Datei)");
}

static void run_extract_tests(const char* tool, const char* dir)
{
    char wav[4096], list[4096], csv1[4096], csv2[4096], log1[4096], log2[4096];
    char argbuf[8192];
    int rc, nOk = 0;

    snprintf(wav, sizeof(wav), "%s/gen_vocal.wav", dir);
    snprintf(list, sizeof(list), "%s/gen_vlist.txt", dir);
    snprintf(csv1, sizeof(csv1), "%s/gen_feat1.csv", dir);
    snprintf(csv2, sizeof(csv2), "%s/gen_feat2.csv", dir);
    snprintf(log1, sizeof(log1), "%s/gen_xlog1.txt", dir);
    snprintf(log2, sizeof(log2), "%s/gen_xlog2.txt", dir);

    CHECK(write_vocal_wav(wav, 72000, 120.0, 48000), "stimmhafte Test-WAV erzeugt");
    write_text(list, wav);

    snprintf(argbuf, sizeof(argbuf),
             "--list \"%s\" --out \"%s\" --overwrite "
             "--lpc-order 48 --coefficients 12 --stride 8",
             list, csv1);
    rc = run_tool(tool, argbuf, log1);
    CHECK(rc == 0, "Extraktion: Exit 0");
    CHECK(file_contains(csv1, "# pitchlab dataset_gen v0.4"),
          "Extraktion: CSV-Kopf (Version v0.4) vorhanden");
    CHECK(file_contains(csv1, "datei,sr,frame,pos,f0,conf,rms,k1,"),
          "Extraktion: Spaltenkopf (mit sr) vorhanden");
    CHECK(count_data_lines(csv1) > 0, "Extraktion: Datenzeilen > 0");
    CHECK(csv_first_sr(csv1) == 48000,
          "Extraktion: Datenzeilen tragen sr=48000");
    CHECK(check_extract_csv(csv1, 12, &nOk) && nOk > 0,
          "Extraktion: mind. ein status=ok, k in -1..1, f0 plausibel");

    /* Determinismus: identische Config in csv2. */
    snprintf(argbuf, sizeof(argbuf),
             "--list \"%s\" --out \"%s\" --overwrite "
             "--lpc-order 48 --coefficients 12 --stride 8",
             list, csv2);
    rc = run_tool(tool, argbuf, log2);
    CHECK(rc == 0 && files_equal(csv1, csv2),
          "Extraktion: zwei Laeufe byte-identisch (Determinismus)");

    /* Golden-Vergleich (Spalte datei ausgenommen). */
    if (getenv("PL_UPDATE_BASELINES") != NULL) {
        CHECK(csv_write_golden(csv1, PL_DATASET_GOLDEN),
              "Extraktion: Golden-Datei aktualisiert (PL_UPDATE_BASELINES)");
    } else {
        CHECK(csv_compare(csv1, PL_DATASET_GOLDEN),
              "Extraktion: CSV == Golden (mit Toleranz)");
    }

    /* Dynamische Rate: eine WAV mit 44,1 kHz muss verarbeitet werden; die Rate
     * steht als eigene Spalte sr=44100 in jeder Datenzeile und im Kopf. Die
     * Golden-Datei bleibt die 48-kHz-Referenz und wird hier NICHT beruehrt. */
    {
        char wav44[4096], list44[4096], csv44[4096], log44[4096], dry44[4096];
        snprintf(wav44, sizeof(wav44), "%s/gen_vocal44.wav", dir);
        snprintf(list44, sizeof(list44), "%s/gen_vlist44.txt", dir);
        snprintf(csv44, sizeof(csv44), "%s/gen_feat44.csv", dir);
        snprintf(log44, sizeof(log44), "%s/gen_xlog44.txt", dir);
        snprintf(dry44, sizeof(dry44), "%s/gen_dry44.txt", dir);

        CHECK(write_vocal_wav(wav44, 66150, 130.0, 44100),
              "44,1-kHz-Test-WAV erzeugt");
        write_text(list44, wav44);

        snprintf(argbuf, sizeof(argbuf),
                 "--list \"%s\" --dry-run --stats", list44);
        rc = run_tool(tool, argbuf, dry44);
        CHECK(rc == 0 && file_contains(dry44, "sr=44100"),
              "44,1 kHz: dry-run meldet sr=44100");

        snprintf(argbuf, sizeof(argbuf),
                 "--list \"%s\" --out \"%s\" --overwrite "
                 "--lpc-order 48 --coefficients 12 --stride 8",
                 list44, csv44);
        rc = run_tool(tool, argbuf, log44);
        CHECK(rc == 0, "44,1 kHz: Extraktion Exit 0");
        CHECK(file_contains(csv44, "datei,sr,frame,pos,f0,"),
              "44,1 kHz: Spaltenkopf mit sr vorhanden");
        CHECK(csv_first_sr(csv44) == 44100,
              "44,1 kHz: Datenzeilen tragen sr=44100");
        CHECK(check_extract_csv(csv44, 12, &nOk) && nOk > 0,
              "44,1 kHz: mind. ein status=ok");
    }

    /* --require-sr als Filter: 48-kHz-Datei mit --require-sr 44100 muss
     * ausgefiltert werden (Exit 2, keine Datenzeilen mit dieser Datei). */
    {
        char csvr[4096], logr[4096];
        snprintf(csvr, sizeof(csvr), "%s/gen_feat_req.csv", dir);
        snprintf(logr, sizeof(logr), "%s/gen_xlog_req.txt", dir);
        snprintf(argbuf, sizeof(argbuf),
                 "--list \"%s\" --out \"%s\" --overwrite --require-sr 44100 "
                 "--lpc-order 48 --coefficients 12 --stride 8",
                 list, csvr);
        rc = run_tool(tool, argbuf, logr);
        /* Alle Dateien ausgefiltert -> keine verwertbare Datei (Exit 4),
         * keine Datenzeilen. */
        CHECK(rc == 4 && count_data_lines(csvr) == 0,
              "--require-sr filtert 48-kHz-Datei aus (Exit 4, 0 Zeilen)");
    }
}

/* Parallel-Determinismus: dieselbe Eingabe mit --jobs 1 und --jobs 4 muss eine
 * byte-identische CSV liefern. Mehrere Dateien in bewusst NICHT alphabetischer
 * Reihenfolge, damit auch die Sortier-/Schreibreihenfolge geprueft wird. */
static void run_parallel_tests(const char* tool, const char* dir)
{
    char wav1[4096], wav2[4096], wav3[4096], wav4[4096];
    char list[4096], csv1[4096], csv4[4096];
    char log1[4096], log4[4096], buf[8192];
    int rc;

    snprintf(wav1, sizeof(wav1), "%s/gen_par1.wav", dir);
    snprintf(wav2, sizeof(wav2), "%s/gen_par2.wav", dir);
    snprintf(wav3, sizeof(wav3), "%s/gen_par3.wav", dir);
    snprintf(wav4, sizeof(wav4), "%s/gen_par4.wav", dir);
    snprintf(list, sizeof(list), "%s/gen_plist.txt", dir);
    snprintf(csv1, sizeof(csv1), "%s/gen_pj1.csv", dir);
    snprintf(csv4, sizeof(csv4), "%s/gen_pj4.csv", dir);
    snprintf(log1, sizeof(log1), "%s/gen_plog1.txt", dir);
    snprintf(log4, sizeof(log4), "%s/gen_plog4.txt", dir);

    CHECK(write_vocal_wav(wav1, 36000, 110.0, 48000), "Parallel: WAV1 erzeugt");
    CHECK(write_vocal_wav(wav2, 36000, 140.0, 48000), "Parallel: WAV2 erzeugt");
    CHECK(write_vocal_wav(wav3, 36000, 180.0, 48000), "Parallel: WAV3 erzeugt");
    CHECK(write_vocal_wav(wav4, 36000, 220.0, 48000), "Parallel: WAV4 erzeugt");

    /* Bewusst verdrehte Reihenfolge (nicht alphabetisch). */
    snprintf(buf, sizeof(buf), "%s\n%s\n%s\n%s\n", wav3, wav1, wav4, wav2);
    write_text(list, buf);

    snprintf(buf, sizeof(buf),
             "--list \"%s\" --out \"%s\" --overwrite --jobs 1 "
             "--lpc-order 48 --coefficients 12 --stride 8",
             list, csv1);
    rc = run_tool(tool, buf, log1);
    CHECK(rc == 0, "Parallel: --jobs 1 Exit 0");

    snprintf(buf, sizeof(buf),
             "--list \"%s\" --out \"%s\" --overwrite --jobs 4 "
             "--lpc-order 48 --coefficients 12 --stride 8",
             list, csv4);
    rc = run_tool(tool, buf, log4);
    CHECK(rc == 0, "Parallel: --jobs 4 Exit 0");

    CHECK(files_equal(csv1, csv4),
          "Parallel: --jobs 1 und --jobs 4 byte-identisch");
}

int main(int argc, char** argv)
{
    const char* tool;
    const char* dir;
    const char* mode = "dry";

    if (argc < 3) {
        fprintf(stderr, "Aufruf: %s <tool> <workdir> [dry|extract|parallel]\n",
                argv[0]);
        return 2;
    }
    tool = argv[1];
    dir = argv[2];
    if (argc >= 4)
        mode = argv[3];

    if (strcmp(mode, "extract") == 0)
        run_extract_tests(tool, dir);
    else if (strcmp(mode, "parallel") == 0)
        run_parallel_tests(tool, dir);
    else
        run_dry_tests(tool, dir);

    if (g_fail == 0) {
        printf("dataset_gen_test (%s): alle Pruefungen bestanden\n", mode);
        return 0;
    }
    printf("dataset_gen_test (%s): %d Fehler\n", mode, g_fail);
    return 1;
}
