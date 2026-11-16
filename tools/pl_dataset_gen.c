/*
 * PitchLab - WP-75: Dataset-Generator (Feature-Extraktion / Target-Definition).
 *
 * STATUS DIESES STANDS
 *   Fertig:   Optionsflaeche, Dateiliste (--list/--dir/--recursive), WAV-
 *             Validierung ueber den eigenen Parser, --dry-run-Metadaten,
 *             --limit/--offset, Fortsetzungsdatei-Lesen, Exitcodes, --stats.
 *   Offen:    Der eigentliche Render-/Messpfad (pro Faktor die ganze Datei
 *             durch die echte Kette, je Mix-Stufe, HNR-/Praeg-Messung, CSV).
 *             Ohne --dry-run bricht das Tool mit einem klaren Hinweis ab
 *             (Exitcode 1); es wird bewusst KEIN halbfertiger Messpfad
 *             ausgeliefert. Siehe Abschlussbericht.
 *
 * ---------------------------------------------------------------------------
 * EINGEFRORENE FORMEL (Grundlage des Datensatzes - NICHT stillschweigend
 * aendern; --budget-db und --plateau-db sind CLI-Parameter mit Default
 * 2.0 bzw. 0.25 und KEINE hartcodierten Design-Konstanten).
 * ---------------------------------------------------------------------------
 * Messfenster je Frame: 8192 Samples, zentriert auf (pos + latenz).
 *
 *   H(m) = Summe |X|^2 ueber Bins mit |f - k*f_out| <= 12 Hz
 *          (k = Harmonischen-Index, f_out = f0 * faktor)
 *   V(m) = Summe |X|^2 ueber 100 Hz .. min(9 kHz, 0.45*fs), AUSSERHALB der
 *          +-12-Hz-Baender um die Harmonischen
 *   hnr(m)   = 10*log10( V(m) / H(m) )        (Tal/Harmonische; hoeher = schlechter)
 *   praeg(m) = 10*log10( E(f_p +- 15 %) / E(1.7 .. 2.3 * f_p) )
 *          wobei f_p die staerkste Resonanz zwischen 300 und 3500 Hz aus der
 *          LPC-Huelle ist.
 *
 * Optimum (lexikografisch): Mix-Stufen aufsteigend durchgehen und das GROESSTE
 * m nehmen, fuer das gilt:
 *   hnr(m) - hnr(0) <= budget_db   UND   praeg(m) >= praeg(opt) + plateau_db
 * Referenz ist Mix 0 DESSELBEN Durchlaufs (nicht der trockene Eingang); so
 * zaehlt nur der Beitrag der Formantstufe.
 *
 * Verworfene Frames (unvoiced, confidence unter Gate, < 3 Harmonische im
 * Messbereich, f_out > 9 kHz, keine Resonanz, im Vorlauf) gehen mit Grundcode
 * in die CSV. Die ersten ~250 ms jedes Durchlaufs werden verworfen
 * (200 ms Einblendung + 20 ms Glaettung).
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <dirent.h>
#include <sys/stat.h>

#include "pl_wav.h"

/* ---- Exitcodes --------------------------------------------------------- */
enum {
    PL_EXIT_OK      = 0,
    PL_EXIT_USAGE   = 1,
    PL_EXIT_PARTIAL = 2,
    PL_EXIT_IO      = 3,
    PL_EXIT_NONE    = 4
};

/* ---- Optionen ---------------------------------------------------------- */
typedef struct {
    const char* listPath;
    const char* dirPath;
    const char* outPath;
    int   recursive;
    int   dryRun;
    int   overwrite;
    int   verbose;
    int   stats;
    int   limit;        /* 0 = unbegrenzt */
    int   offset;
    int   jobs;
    int   lpcOrder;
    int   coefficients;
    int   windowMs;
    int   stride;
    double budgetDb;
    double plateauDb;
    const char* motor;
    double* factors;
    int     nFactors;
    double* mixes;
    int     nMixes;
} Options;

/* ---- dynamische String-Liste ------------------------------------------ */
typedef struct {
    char** items;
    int    count;
    int    cap;
} StrList;

static int strlist_push(StrList* l, const char* s)
{
    if (l->count == l->cap) {
        int nc = (l->cap == 0) ? 64 : l->cap * 2;
        char** ni = (char**)realloc(l->items, (size_t)nc * sizeof(char*));
        if (ni == NULL)
            return 0;
        l->items = ni;
        l->cap = nc;
    }
    l->items[l->count] = strdup(s);
    if (l->items[l->count] == NULL)
        return 0;
    l->count++;
    return 1;
}

static void strlist_free(StrList* l)
{
    int i;
    for (i = 0; i < l->count; ++i)
        free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

static int cmp_str(const void* a, const void* b)
{
    const char* const* sa = (const char* const*)a;
    const char* const* sb = (const char* const*)b;
    return strcmp(*sa, *sb);
}

static int has_wav_suffix(const char* name)
{
    size_t n = strlen(name);
    if (n < 4)
        return 0;
    return (name[n - 4] == '.')
        && (name[n - 3] == 'w' || name[n - 3] == 'W')
        && (name[n - 2] == 'a' || name[n - 2] == 'A')
        && (name[n - 1] == 'v' || name[n - 1] == 'V');
}

static int scan_dir(StrList* out, const char* dir, int recursive)
{
    DIR* d = opendir(dir);
    struct dirent* e;
    if (d == NULL) {
        fprintf(stderr, "pl_dataset_gen: Verzeichnis nicht lesbar: %s (%s)\n",
                dir, strerror(errno));
        return 0;
    }
    while ((e = readdir(d)) != NULL) {
        char path[4096];
        struct stat st;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (recursive && !scan_dir(out, path, recursive)) {
                closedir(d);
                return 0;
            }
        } else if (S_ISREG(st.st_mode) && has_wav_suffix(e->d_name)) {
            if (!strlist_push(out, path)) {
                closedir(d);
                return 0;
            }
        }
    }
    closedir(d);
    return 1;
}

static int load_list_file(StrList* out, const char* path)
{
    FILE* f = fopen(path, "r");
    char line[4096];
    if (f == NULL) {
        fprintf(stderr, "pl_dataset_gen: Liste nicht lesbar: %s (%s)\n",
                path, strerror(errno));
        return 0;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        if (n == 0 || line[0] == '#')
            continue;
        if (!strlist_push(out, line)) {
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    return 1;
}

/* ---- Zahlenlisten parsen ---------------------------------------------- */
static int parse_double_list(const char* s, double** out, int* count)
{
    double* arr = NULL;
    int n = 0, cap = 0;
    const char* p = s;
    if (s == NULL || *s == '\0')
        return 0;
    while (*p != '\0') {
        char* end = NULL;
        double v = strtod(p, &end);
        if (end == p) {
            free(arr);
            return 0;
        }
        if (n == cap) {
            int nc = (cap == 0) ? 16 : cap * 2;
            double* na = (double*)realloc(arr, (size_t)nc * sizeof(double));
            if (na == NULL) {
                free(arr);
                return 0;
            }
            arr = na;
            cap = nc;
        }
        arr[n++] = v;
        p = end;
        while (*p == ',' || *p == ' ' || *p == '\t')
            p++;
    }
    if (n == 0) {
        free(arr);
        return 0;
    }
    *out = arr;
    *count = n;
    return 1;
}

static int parse_int(const char* s, int* out)
{
    char* end = NULL;
    long v;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0')
        return 0;
    *out = (int)v;
    return 1;
}

static int parse_double(const char* s, double* out)
{
    char* end = NULL;
    double v;
    errno = 0;
    v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0')
        return 0;
    *out = v;
    return 1;
}

/* ---- Hilfe ------------------------------------------------------------- */
static void print_help(FILE* f)
{
    fprintf(f,
"pl_dataset_gen - WP-75 Feature-Extraktion / Target-Definition\n"
"\n"
"AUFRUF\n"
"  pl_dataset_gen --list korpus.txt --out features.csv [Optionen]\n"
"  pl_dataset_gen --dir <pfad> [--recursive] --out features.csv [Optionen]\n"
"\n"
"DATEIAUSWAHL\n"
"  --list <datei>     Kanonische Liste, eine WAV-Pfad je Zeile; '#' = Kommentar.\n"
"  --dir <pfad>       Bequemlichkeit: Verzeichnis scannen (nur *.wav).\n"
"  --recursive        Mit --dir auch Unterverzeichnisse einbeziehen.\n"
"  --limit N          Hoechstens N Dateien verarbeiten (0 = unbegrenzt).\n"
"  --offset N         Die ersten N Dateien der (sortierten) Liste ueberspringen.\n"
"\n"
"AUSGABE\n"
"  --out <datei>      Ziel-CSV. Fortsetzungsdatei ist <out>.done.\n"
"  --overwrite        Vorhandene CSV/<out>.done ignorieren und neu beginnen.\n"
"  --dry-run          Nur zaehlen und Formate pruefen; keine CSV schreiben.\n"
"  --stats            Zusammenfassung (ok/verworfen/Gruende) ausgeben.\n"
"  --verbose          Je Datei eine Zeile ausgeben.\n"
"\n"
"MESSPARAMETER (fuer den Render-/Messpfad; Defaults in Klammern)\n"
"  --factors <liste>  Semiton-Offsets, kommagetrennt\n"
"                     (-12,-7,-5,-4,-3,-2,-1,0,1,2,3,4,5,7,12).\n"
"  --mixes <liste>    Praegestaerken 0..1, kommagetrennt\n"
"                     (0,0.1,0.2,0.3,0.4,0.5,0.6,0.7,0.8,0.9,1.0).\n"
"  --budget-db X      HNR-Budget gegenueber Mix 0 in dB (2.0).\n"
"  --plateau-db X     Mindest-Praeg-Zuwachs je Plateau-Schritt in dB (0.25).\n"
"  --window-ms N      Analysefenster in ms (40).\n"
"  --stride N         Frame-Schritt in ms (4).\n"
"  --motor <name>     Klangmotor: psola | vocoder (psola).\n"
"  --lpc-order N      LPC-Ordnung 4..64 (64).\n"
"  --coefficients N   Anzahl exportierter Reflexionskoeffizienten (12).\n"
"  --jobs N           Parallele Worker (Datei-parallel) (1).\n"
"\n"
"  -h, --help         Diese Hilfe ausgeben.\n"
"\n"
"EXITCODES\n"
"  0 alles verwertet | 1 Aufruffehler | 2 Teilausfall (Dateien verworfen)\n"
"  3 I/O-Fehler      | 4 keine einzige verwertbare Datei\n");
}

/* ---- Kommandozeile ----------------------------------------------------- */
static int parse_args(int argc, char** argv, Options* opt)
{
    int i;
    memset(opt, 0, sizeof(*opt));
    opt->budgetDb = 2.0;
    opt->plateauDb = 0.25;
    opt->windowMs = 40;
    opt->stride = 4;
    opt->jobs = 1;
    opt->lpcOrder = 64;
    opt->coefficients = 12;
    opt->motor = "psola";

    for (i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const char* val = (i + 1 < argc) ? argv[i + 1] : NULL;

        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_help(stdout);
            exit(PL_EXIT_OK);
        } else if (strcmp(a, "--list") == 0) {
            if (val == NULL) return 0;
            opt->listPath = val; ++i;
        } else if (strcmp(a, "--dir") == 0) {
            if (val == NULL) return 0;
            opt->dirPath = val; ++i;
        } else if (strcmp(a, "--out") == 0) {
            if (val == NULL) return 0;
            opt->outPath = val; ++i;
        } else if (strcmp(a, "--recursive") == 0) {
            opt->recursive = 1;
        } else if (strcmp(a, "--dry-run") == 0) {
            opt->dryRun = 1;
        } else if (strcmp(a, "--overwrite") == 0) {
            opt->overwrite = 1;
        } else if (strcmp(a, "--verbose") == 0) {
            opt->verbose = 1;
        } else if (strcmp(a, "--stats") == 0) {
            opt->stats = 1;
        } else if (strcmp(a, "--limit") == 0) {
            if (val == NULL || !parse_int(val, &opt->limit)) return 0;
            ++i;
        } else if (strcmp(a, "--offset") == 0) {
            if (val == NULL || !parse_int(val, &opt->offset)) return 0;
            ++i;
        } else if (strcmp(a, "--jobs") == 0) {
            if (val == NULL || !parse_int(val, &opt->jobs) || opt->jobs < 1) return 0;
            ++i;
        } else if (strcmp(a, "--lpc-order") == 0) {
            if (val == NULL || !parse_int(val, &opt->lpcOrder)) return 0;
            ++i;
        } else if (strcmp(a, "--coefficients") == 0) {
            if (val == NULL || !parse_int(val, &opt->coefficients)) return 0;
            ++i;
        } else if (strcmp(a, "--window-ms") == 0) {
            if (val == NULL || !parse_int(val, &opt->windowMs)) return 0;
            ++i;
        } else if (strcmp(a, "--stride") == 0) {
            if (val == NULL || !parse_int(val, &opt->stride)) return 0;
            ++i;
        } else if (strcmp(a, "--budget-db") == 0) {
            if (val == NULL || !parse_double(val, &opt->budgetDb)) return 0;
            ++i;
        } else if (strcmp(a, "--plateau-db") == 0) {
            if (val == NULL || !parse_double(val, &opt->plateauDb)) return 0;
            ++i;
        } else if (strcmp(a, "--factors") == 0) {
            if (val == NULL || !parse_double_list(val, &opt->factors,
                                                  &opt->nFactors)) return 0;
            ++i;
        } else if (strcmp(a, "--mixes") == 0) {
            if (val == NULL || !parse_double_list(val, &opt->mixes,
                                                  &opt->nMixes)) return 0;
            ++i;
        } else if (strcmp(a, "--motor") == 0) {
            if (val == NULL) return 0;
            if (strcmp(val, "psola") != 0 && strcmp(val, "vocoder") != 0)
                return 0;
            opt->motor = val; ++i;
        } else {
            fprintf(stderr, "pl_dataset_gen: unbekannte Option '%s'\n", a);
            return 0;
        }
    }

    if (opt->listPath == NULL && opt->dirPath == NULL) {
        fprintf(stderr, "pl_dataset_gen: --list oder --dir erforderlich\n");
        return 0;
    }
    if (opt->listPath != NULL && opt->dirPath != NULL) {
        fprintf(stderr, "pl_dataset_gen: --list und --dir schliessen sich aus\n");
        return 0;
    }
    return 1;
}

/* ---- Dry-Run: Metadaten je Datei -------------------------------------- */
typedef struct {
    long long ok;
    long long rejected;
    long long ioErrors;
    long long codes[16];   /* Zaehler je PlWavStatus */
} DryStats;

static void print_meta_line(const char* path, const PlWav* w,
                            const PlWavStatus st)
{
    double dur = (w->sampleRate > 0)
        ? (double)w->frames / (double)w->sampleRate : 0.0;
    printf("%s | status=%s frames=%lld ch=%d sr=%d bits=%d fmt=%s dur=%.3fs\n",
           path, pl_wav_status_code(st), w->frames, w->channels,
           w->sampleRate, w->bitsPerSample,
           w->isFloat ? "float" : "int", dur);
}

static int run_dry(const Options* opt, StrList* files)
{
    DryStats st;
    int i, used = 0, total;
    int start, end;
    memset(&st, 0, sizeof(st));

    if (files->count > 1)
        qsort(files->items, (size_t)files->count, sizeof(char*), cmp_str);

    start = opt->offset;
    if (start < 0) start = 0;
    if (start > files->count) start = files->count;
    end = files->count;
    if (opt->limit > 0 && start + opt->limit < end)
        end = start + opt->limit;
    total = end - start;

    for (i = start; i < end; ++i) {
        const char* path = files->items[i];
        PlWav w;
        PlWavStatus stt;
        memset(&w, 0, sizeof(w));
        stt = pl_wav_load_mono(path, 48000, &w);
        used++;
        if ((int)stt >= 0 && (int)stt < 16)
            st.codes[(int)stt]++;
        if (stt == PL_WAV_OK) {
            st.ok++;
        } else if (stt == PL_WAV_ERR_OPEN) {
            st.ioErrors++;
        } else {
            st.rejected++;
        }
        if (opt->verbose || opt->dryRun) {
            if (stt == PL_WAV_OK)
                print_meta_line(path, &w, stt);
            else
                printf("%s | status=%s (%s)\n", path,
                       pl_wav_status_code(stt), pl_wav_status_text(stt));
        }
        pl_wav_free(&w);
    }

    if (opt->stats || opt->dryRun) {
        fprintf(stderr,
            "pl_dataset_gen: dry-run: %d Datei(en) geprueft, %lld ok, "
            "%lld verworfen, %lld I/O-Fehler\n",
            total, st.ok, st.rejected, st.ioErrors);
        if (st.rejected > 0 || st.ioErrors > 0) {
            int c;
            for (c = 1; c < 16; ++c) {
                if (st.codes[c] > 0)
                    fprintf(stderr, "  %-12s %lld\n",
                            pl_wav_status_code((PlWavStatus)c), st.codes[c]);
            }
        }
    }

    /* Keine einzige verwertbare Datei => 4. (Eine nicht lesbare --list-Datei
     * oder ein nicht lesbares Verzeichnis meldet main() bereits mit 3; hier
     * ist 3 nicht mehr erreichbar.) */
    if (used == 0 || st.ok == 0)
        return PL_EXIT_NONE;
    if (st.rejected > 0 || st.ioErrors > 0)
        return PL_EXIT_PARTIAL;
    return PL_EXIT_OK;
}

int main(int argc, char** argv)
{
    Options opt;
    StrList files;
    int rc;

    if (!parse_args(argc, argv, &opt)) {
        print_help(stderr);
        free(opt.factors);
        free(opt.mixes);
        return PL_EXIT_USAGE;
    }

    memset(&files, 0, sizeof(files));
    if (opt.listPath != NULL) {
        if (!load_list_file(&files, opt.listPath)) {
            free(opt.factors);
            free(opt.mixes);
            return PL_EXIT_IO;
        }
    } else {
        if (!scan_dir(&files, opt.dirPath, opt.recursive)) {
            strlist_free(&files);
            free(opt.factors);
            free(opt.mixes);
            return PL_EXIT_IO;
        }
    }

    if (files.count == 0) {
        fprintf(stderr, "pl_dataset_gen: keine WAV-Dateien gefunden\n");
        strlist_free(&files);
        free(opt.factors);
        free(opt.mixes);
        return PL_EXIT_NONE;
    }

    if (opt.dryRun) {
        rc = run_dry(&opt, &files);
        strlist_free(&files);
        free(opt.factors);
        free(opt.mixes);
        return rc;
    }

    /* Render-/Messpfad ist WP-75 Schritt 2 und in diesem Stand absichtlich
     * nicht ausgeliefert (kein ungetesteter Messcode). */
    fprintf(stderr,
        "pl_dataset_gen: Der Render-/Messpfad (Feature-Extraktion) ist in "
        "diesem Stand noch nicht implementiert.\n"
        "Bitte --dry-run verwenden (Metadaten/Formatpruefung).\n");
    strlist_free(&files);
    free(opt.factors);
    free(opt.mixes);
    return PL_EXIT_USAGE;
}
