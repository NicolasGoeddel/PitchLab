/*
 * PitchLab - WP-75: Dataset-Generator (Feature-Extraktion / Target-Definition).
 *
 * STATUS DIESES STANDS
 *   Fertig:   Optionsflaeche, Dateiliste (--list/--dir/--recursive), WAV-
 *             Validierung ueber den eigenen Parser, --dry-run-Metadaten,
 *             --limit/--offset, Fortsetzungsdatei, Exitcodes, --stats.
 *             RENDER-/MESSPFAD: pro Faktor die ganze Datei durch die nackte
 *             DSP-Kette (gemeinsame LPC-Analyse + whitening + PSOLA + Forward-
 *             Filter), je Mix-Stufe ein vollstaendiger Durchlauf, HNR-/Praeg-
 *             Messung je Frame, lexikografisches Optimum, CSV mit vollstaendigem
 *             Kopf, Fortsetzen ueber <out>.done.
 *             DATEI-PARALLELITAET (--jobs N): N pthread-Worker, je Datei eigene
 *             DSP-Instanzen; der Hauptthread schreibt strikt in Listenreihen-
 *             folge - die Ausgabe ist bei jedem N byte-identisch zu N=1.
 *
 * ---------------------------------------------------------------------------
 * KETTE (Nutzerentscheidung: NACKTE DSP-KETTE, nicht pl_instance)
 * ---------------------------------------------------------------------------
 * Bewusst OHNE Gate/Limiter/Voice-Mix, damit die HNR nicht verfaelscht wird:
 *   PL_LpcShared  - gemeinsame Analyse des Eingangs (einmal je 128er-Frame)
 *   PL_Lpc        - whitening (pl_lpc_analyze) und Forward-Filter
 *                   (pl_lpc_synthesize), Praegestaerke formantMix
 *   PL_PsolaVoice - Tonhoehenverschiebung auf dem Residuum
 * Die Auto-Kurve der Praegestaerke ist fuer die Datenerhebung AUS
 * (pl_lpc_set_auto_amount_enabled(0)), sonst saettigt der effektive Mix bei
 * hohen Faktoren; am Ende des Laufs wieder auf 1 (kein Zustandsleck).
 *
 * Faktoren sind RATIO-FAKTOREN (0.5 .. 4.0), keine Halbtoene.
 *
 * ---------------------------------------------------------------------------
 * MESSFENSTER UND BANDBREITE (Messentscheidung, belegt)
 * ---------------------------------------------------------------------------
 * Messfenster 4096 Samples (85,3 ms bei 48 kHz), Hann-Fenster, zentriert auf
 * (pos + Latenz) im Ausgang; die Eingangsgroessen (f0/conf/rms) gehoeren zu
 * pos im Eingang.
 *
 * Aufloesung: ein Bin = fs/4096 = 11,72 Hz. Das vom Auftrag genannte
 * +-12-Hz-Band waere nur ~1,02 Bin breit - SCHMALER als die halbe
 * Hann-Hauptkeule (2 Bins). Messung auf einem Saegezahn (F0 = 80 Hz, Rauschen
 * -40 dB): der scheinbare HNR springt zwischen +-12 Hz und +-2 Bins um
 * 4,5 dB, allein durch die Bandbreite (H steigt 17,6 -> 28,1; V faellt
 * 24 -> 13,6). Deshalb gilt:
 *
 *     halbe Bandbreite = max( 12 Hz , 1.5 * binHz )
 *
 * Bei 4096/48 kHz = 17,58 Hz (1,5 Bins). Die Untergrenze "1,5 Bins" ist
 * eingehalten; die 12-Hz-Zahl bleibt als Untergrenze fuer feinere Fenster
 * (z. B. 8192: 1,5 Bins = 8,8 Hz < 12 Hz). Bei 80 Hz bleiben 3,8 Bins echtes
 * Tal zwischen den Harmonischen - ein sinnvolles Verhaeltnis.
 *
 * ---------------------------------------------------------------------------
 * FORMEL
 * ---------------------------------------------------------------------------
 *   H(m) = Summe |X|^2 ueber Bins mit |f - k*f_out| <= halbe_bandbreite
 *          (k = Harmonischen-Index, f_out = f0 * faktor)
 *   V(m) = Summe |X|^2 ueber 100 Hz .. min(9 kHz, 0.45*fs), AUSSERHALB der
 *          Baender um die Harmonischen
 *   hnr(m)   = 10*log10( V(m) / H(m) )        (Tal/Harmonische)
 *          VORZEICHEN: V = Tal (Rauschen zwischen den Harmonischen), H =
 *          Harmonische. Ist das Tal leise, wird der Bruch klein und hnr
 *          NEGATIV. Also gilt: NEGATIV IST GUT (leises Tal = wenig Rauschen).
 *          Ueblich ist H/N (dann positiv = gut); hier bewusst umgekehrt, damit
 *          ein spaeteres Training die Richtung nicht verwechselt.
 *   praeg(m) = 10*log10( E(f_p +- 15 %) / E(1.7 .. 2.3 * f_p) )
 *          f_p = staerkste Resonanz 300..3500 Hz aus der LPC-Huelle. Die
 *          Huelle stammt aus dem k-Vektor, der mit DEM Delay der Kette
 *          abgegriffen wird (Zeitbezug wie im Forward-Filter).
 *
 * Optimum (lexikografisch): Mix-Stufen aufsteigend; das GROESSTE m nimmt man,
 * fuer das gilt:
 *   hnr(m) - hnr(0) <= budget_db   UND   praeg(m) >= praeg(opt) + plateau_db
 * Referenz ist Mix 0 DESSELBEN Durchlaufs (nur der Beitrag der Formantstufe).
 *
 * Verworfene Frames (unvoiced, confidence unter Gate, < 3 Harmonische im
 * Messbereich, f_out > 9 kHz, keine Resonanz, im Vorlauf, Fenster am Rand)
 * gehen mit Grundcode in die CSV. Die ersten 250 ms jedes Durchlaufs werden
 * verworfen.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include "pl_wav.h"
#include "pl_lpc.h"
#include "pl_psola.h"
#include "pl_pitch_detect.h"
#include "pl_fft.h"

/* ---- Exitcodes --------------------------------------------------------- */
enum {
    PL_EXIT_OK      = 0,
    PL_EXIT_USAGE   = 1,
    PL_EXIT_PARTIAL = 2,
    PL_EXIT_IO      = 3,
    PL_EXIT_NONE    = 4
};

/* Signal-Flag: 1, sobald Strg-C/SIGTERM eintrifft. Nur gesetzt, nie
 * zurueckgesetzt; Worker pruefen es zwischen zwei Dateien. */
static volatile sig_atomic_t g_interrupt = 0;

static void dg_on_signal(int sig)
{
    (void)sig;
    g_interrupt = 1;
}

#define DG_FS              ( 48000.0 )
#define DG_FRAME           ( 128 )   /* Hop der Kette (Poly-Frame) */
#define DG_PREROLL_SEC     ( 0.25 )
#define DG_FMIN_HZ         ( 100.0 )
#define DG_FMAX_HZ         ( 9000.0 )
#define DG_CONF_GATE       ( 0.7 )
#define DG_TOOL_VERSION    "0.2"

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
    int   windowSamples;
    int   stride;       /* Frame-Schritt in ms */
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
"MESSPARAMETER (Defaults in Klammern)\n"
"  --factors <liste>  RATIO-Faktoren, kommagetrennt\n"
"                     (0.5,0.6,0.75,0.8,0.9,1.0,1.12,1.25,1.5,2.0,3.0,4.0).\n"
"  --mixes <liste>    Praegestaerken 0..1, kommagetrennt\n"
"                     (0,0.1,0.2,0.3,0.4,0.5,0.6,0.7,0.8,0.9,1.0).\n"
"  --budget-db X      HNR-Budget gegenueber Mix 0 in dB (2.0).\n"
"  --plateau-db X     Mindest-Praeg-Zuwachs je Plateau-Schritt in dB (0.25).\n"
"  --window-samples N Messfenster in Samples, Zweierpotenz (4096).\n"
"  --window-ms N      Alternativ: Messfenster in ms (wird in Samples umgerechnet).\n"
"  --stride N         Frame-Schritt in ms (4).\n"
"  --motor <name>     Klangmotor; in diesem Stand nur 'psola'.\n"
"  --lpc-order N      LPC-Ordnung 4..64 (64).\n"
"  --coefficients N   Anzahl exportierter Reflexionskoeffizienten (12).\n"
"  --jobs N           Parallele Worker (Datei-parallel). 0 = Kerne-1 (1).\n"
"                     Die Ausgabe bleibt bei jedem N byte-identisch.\n"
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
    opt->stride = 4;
    opt->jobs = 1;
    opt->lpcOrder = 64;
    opt->coefficients = 12;
    opt->windowSamples = 4096;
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
            if (val == NULL || !parse_int(val, &opt->jobs) || opt->jobs < 0) return 0;
            ++i;
        } else if (strcmp(a, "--lpc-order") == 0) {
            if (val == NULL || !parse_int(val, &opt->lpcOrder)) return 0;
            ++i;
        } else if (strcmp(a, "--coefficients") == 0) {
            if (val == NULL || !parse_int(val, &opt->coefficients)) return 0;
            ++i;
        } else if (strcmp(a, "--window-samples") == 0) {
            if (val == NULL || !parse_int(val, &opt->windowSamples)) return 0;
            ++i;
        } else if (strcmp(a, "--window-ms") == 0) {
            int ms = 0;
            if (val == NULL || !parse_int(val, &ms) || ms < 2) return 0;
            opt->windowSamples = (int)((double)ms * DG_FS / 1000.0 + 0.5);
            ++i;
        } else if (strcmp(a, "--stride") == 0) {
            if (val == NULL || !parse_int(val, &opt->stride) || opt->stride < 1) return 0;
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
            if (strcmp(val, "psola") != 0) {
                fprintf(stderr,
                    "pl_dataset_gen: --motor '%s' wird in diesem Stand nicht "
                    "unterstuetzt (nur die PSOLA+LPC-Kette).\n", val);
                return 0;
            }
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
    if (!opt->dryRun && opt->outPath == NULL) {
        fprintf(stderr, "pl_dataset_gen: --out erforderlich (ausser bei --dry-run)\n");
        return 0;
    }
    if (opt->lpcOrder < 4 || opt->lpcOrder > PL_LPC_ORDER) {
        fprintf(stderr, "pl_dataset_gen: --lpc-order muss 4..%d sein\n",
                PL_LPC_ORDER);
        return 0;
    }
    if (opt->coefficients < 1 || opt->coefficients > PL_LPC_ORDER) {
        fprintf(stderr, "pl_dataset_gen: --coefficients muss 1..%d sein\n",
                PL_LPC_ORDER);
        return 0;
    }
    if (opt->windowSamples < 256
        || (opt->windowSamples & (opt->windowSamples - 1)) != 0) {
        fprintf(stderr, "pl_dataset_gen: --window-samples muss Zweierpotenz "
                        ">= 256 sein\n");
        return 0;
    }
    if (opt->nMixes > 0) {
        int i2;
        for (i2 = 0; i2 < opt->nMixes; ++i2) {
            if (opt->mixes[i2] < 0.0 || opt->mixes[i2] > 1.0) {
                fprintf(stderr, "pl_dataset_gen: --mixes muss in 0..1 liegen\n");
                return 0;
            }
        }
        if (fabs(opt->mixes[0]) > 1e-12) {
            fprintf(stderr, "pl_dataset_gen: erste Mix-Stufe muss 0 sein "
                            "(Referenz fuer das Optimum)\n");
            return 0;
        }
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

    if (used == 0 || st.ok == 0)
        return PL_EXIT_NONE;
    if (st.rejected > 0 || st.ioErrors > 0)
        return PL_EXIT_PARTIAL;
    return PL_EXIT_OK;
}

/* ======================================================================== */
/*  RENDER-/MESSPFAD                                                        */
/* ======================================================================== */

enum {
    DG_ST_OK = 0,
    DG_ST_PREROLL,
    DG_ST_UNVOICED,
    DG_ST_CONF,
    DG_ST_FEW,
    DG_ST_FOUT,
    DG_ST_NOFORMANT,
    DG_ST_EDGE,
    DG_ST_COUNT
};

static const char* dg_status_code(int s)
{
    switch (s) {
    case DG_ST_OK:        return "ok";
    case DG_ST_PREROLL:   return "preroll";
    case DG_ST_UNVOICED:  return "unvoiced";
    case DG_ST_CONF:      return "conf_low";
    case DG_ST_FEW:       return "few_harm";
    case DG_ST_FOUT:      return "fout_high";
    case DG_ST_NOFORMANT: return "no_formant";
    case DG_ST_EDGE:      return "edge";
    default:              return "?";
    }
}

/* Halbe Bandbreite des harmonischen Bandes (Messentscheidung, siehe Kopf). */
static double dg_band_half_hz(int n, double fs)
{
    double binHz = fs / (double)n;
    double b = 1.5 * binHz;
    return (b < 12.0) ? 12.0 : b;
}

/* ---- FFT-Fenster ------------------------------------------------------- */
typedef struct {
    void*           h;
    int             n;
    int             nbins;
    double          binHz;
    float_complex*  td;
    float_complex*  fd;
    double*         win;
    double*         psd;
} DgFft;

static int dg_fft_init(DgFft* f, int n, double fs)
{
    int i;
    memset(f, 0, sizeof(*f));
    f->n = n;
    f->nbins = n / 2 + 1;
    f->binHz = fs / (double)n;
    if (!pl_fft_create(&f->h, n))
        return 0;
    f->td = (float_complex*)calloc((size_t)n, sizeof(float_complex));
    f->fd = (float_complex*)calloc((size_t)n, sizeof(float_complex));
    f->win = (double*)malloc((size_t)n * sizeof(double));
    f->psd = (double*)malloc((size_t)f->nbins * sizeof(double));
    if (f->td == NULL || f->fd == NULL || f->win == NULL || f->psd == NULL)
        return 0;
    for (i = 0; i < n; ++i)
        f->win[i] = 0.5 - 0.5 * cos(2.0 * 3.14159265358979323846
                                    * (double)i / (double)(n - 1));
    return 1;
}

static void dg_fft_free(DgFft* f)
{
    if (f->h != NULL)
        pl_fft_destroy(&f->h);
    free(f->td);
    free(f->fd);
    free(f->win);
    free(f->psd);
    memset(f, 0, sizeof(*f));
}

/* Spektrum eines Fensters, zentriert auf `center` im Signal sig. Der Aufrufer
 * hat geprueft, dass das Fenster ganz im Signal liegt. */
static void dg_psd_window(DgFft* f, const float* sig, long long center)
{
    long long start = center - (long long)(f->n / 2);
    int i;
    for (i = 0; i < f->n; ++i)
        f->td[i] = cmplxf((float)((double)sig[start + i] * f->win[i]), 0.0f);
    pl_fft_forward(f->h, f->td, f->fd);
    for (i = 0; i < f->nbins; ++i) {
        double re = creal(f->fd[i]);
        double im = cimag(f->fd[i]);
        f->psd[i] = re * re + im * im;
    }
}

static int dg_window_ok(long long center, long long nframes, int n)
{
    return (center - (long long)(n / 2) >= 0
            && center + (long long)(n / 2) <= nframes);
}

/* H (harmonisch) und V (Tal) im Messbereich. */
static void dg_hv(const DgFft* f, double fOut, double half, double fhi,
                  double* H, double* V)
{
    int i;
    int kmax = (int)floor(fhi / fOut + 1e-9);
    *H = 0.0;
    *V = 0.0;
    if (fOut <= 0.0)
        return;
    for (i = 0; i < f->nbins; ++i) {
        double fb = (double)i * f->binHz;
        int k, inBand;
        if (fb < DG_FMIN_HZ || fb > fhi)
            continue;
        k = (int)floor(fb / fOut + 0.5);
        inBand = (k >= 1 && k <= kmax
                  && fabs(fb - (double)k * fOut) <= half);
        if (inBand)
            *H += f->psd[i];
        else
            *V += f->psd[i];
    }
}

/* Praegung: Energie um f_p gegen den Bereich darueber. */
static double dg_praeg(const DgFft* f, double fp)
{
    double e1 = 0.0, e2 = 0.0;
    double lo1 = fp * 0.85, hi1 = fp * 1.15;
    double lo2 = fp * 1.7,  hi2 = fp * 2.3;
    int i;
    if (!(fp > 0.0))
        return 0.0;
    for (i = 0; i < f->nbins; ++i) {
        double fb = (double)i * f->binHz;
        if (fb >= lo1 && fb <= hi1)
            e1 += f->psd[i];
        if (fb >= lo2 && fb <= hi2)
            e2 += f->psd[i];
    }
    if (e1 <= 0.0 || e2 <= 0.0)
        return 0.0;
    return 10.0 * log10(e1 / e2);
}

/* Staerkste Resonanz 300..3500 Hz aus dem ungedaempften k-Vektor. Die
 * Reflexionskoeffizienten werden per Levinson-Rekursion in die Praediktor-
 * koeffizienten a[1..order] gewandelt; gesucht wird das Maximum von |1/A(w)|. */
static int dg_formant_from_k(const double* k, int order, double fs, double* fpOut)
{
    double a[PL_LPC_ORDER + 1];
    double tmp[PL_LPC_ORDER + 1];
    int m, i;
    double bestF = 0.0, bestMag = 0.0;
    double f;

    if (order < 1 || order > PL_LPC_ORDER)
        return 0;
    /* Rekursion EXAKT wie lpc_from_reflection() im Kern: A(z)=1 - sum a[k]z^-k
     * mit a_m[j] = a_{m-1}[j] - k_m*a_{m-1}[m-j], a_m[m] = k_m. */
    a[0] = 1.0;
    for (i = 1; i <= PL_LPC_ORDER; ++i)
        a[i] = 0.0;
    for (m = 1; m <= order; ++m) {
        double km = k[m - 1];
        for (i = 0; i <= order; ++i)
            tmp[i] = a[i];
        a[m] = km;
        for (i = 1; i < m; ++i)
            a[i] = tmp[i] - km * tmp[m - i];
    }

    for (f = 300.0; f <= 3500.0; f += 2.0) {
        double w = 2.0 * 3.14159265358979323846 * f / fs;
        double re = 1.0, im = 0.0;
        for (i = 1; i <= order; ++i) {
            /* A(e^{jw}) = 1 - sum a[i] e^{-jwi} */
            re -= a[i] * cos(w * (double)i);
            im += a[i] * sin(w * (double)i);
        }
        {
            double mag2 = re * re + im * im;
            double inv = 1.0 / (mag2 + 1e-30);
            if (inv > bestMag) {
                bestMag = inv;
                bestF = f;
            }
        }
    }
    if (bestF <= 0.0 || !isfinite(bestF))
        return 0;
    *fpOut = bestF;
    return 1;
}

/* ---- Eingangsgroessen mit Zeitstempel --------------------------------- */
typedef struct {
    long long t;
    float     f0, conf, rms;
    int       voiced;
} DgDetFrame;

typedef struct {
    long long t;
    int       n;
    double    k[PL_LPC_ORDER];
} DgKFrame;

static int last_le_det(const DgDetFrame* a, long long n, long long T)
{
    int lo = 0, hi = (int)n - 1, r = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (a[mid].t <= T) { r = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    return r;
}

static int last_le_k(const DgKFrame* a, long long n, long long T)
{
    int lo = 0, hi = (int)n - 1, r = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (a[mid].t <= T) { r = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    return r;
}

/* Einmal-Durchlauf ueber den Eingang: Detektor-Frames und k-Vektor je 128er-
 * Block MIT Zeitstempel. k stammt aus der gemeinsamen Analyse. */
static int dg_analyze_input(const float* in, long long nframes, double fs,
                            int order,
                            DgDetFrame** detOut, long long* nDetOut,
                            DgKFrame** kOut, long long* nKOut)
{
    PL_LpcShared* sh;
    PL_PitchDetector* det;
    DgDetFrame* detArr = NULL;
    DgKFrame* kArr = NULL;
    int cap = 0, nDet = 0, nK = 0;
    long long off = 0;
    int ok = 1;
    PL_PitchResult res;

    /* WICHTIG (Determinismus): pl_pitch_detect_process fuellt `res` nur, wenn
     * tatsaechlich ein Frame analysiert wurde (Rueckgabe 1); sonst bleibt es
     * unberuehrt. Frueher stand `res` in der Schleife und trug dadurch
     * zufaellig den Wert des vorigen Durchlaufs - auf dem Stack des Haupt-
     * threads anders als auf dem eines Workers. Einmalige Nullung vor der
     * Schleife macht aus diesem Zufall eine definierte Weitergabe: bis zur
     * ersten Analyse 0, danach der jeweils letzte gueltige Wert. */
    memset(&res, 0, sizeof(res));

    sh = pl_lpc_shared_create(1, fs, DG_FRAME);
    det = pl_pitch_detect_create();
    if (sh == NULL || det == NULL) {
        pl_lpc_shared_destroy(&sh);
        pl_pitch_detect_destroy(&det);
        return 0;
    }
    pl_lpc_shared_set_order(sh, order);
    pl_pitch_detect_prepare(det, fs);
    pl_pitch_detect_setRmsGate(det, 1e-6f);
    pl_pitch_detect_setConfidenceGate(det, 0.0f);  /* Gate pruefen wir selbst */

    while (off < nframes && ok) {
        int n = (int)((nframes - off) < DG_FRAME
                      ? (nframes - off) : DG_FRAME);
        const float* inPtr[1];
        int framePos = 0;

        if (nDet == cap) {
            int nc = (cap == 0) ? 256 : cap * 2;
            DgDetFrame* nd = (DgDetFrame*)realloc(detArr,
                                                  (size_t)nc * sizeof(*nd));
            DgKFrame* nk = (DgKFrame*)realloc(kArr, (size_t)nc * sizeof(*nk));
            if (nd == NULL || nk == NULL) {
                if (nd) detArr = nd;
                if (nk) kArr = nk;
                ok = 0;
                break;
            }
            detArr = nd;
            kArr = nk;
            cap = nc;
        }

        inPtr[0] = in + off;
        pl_lpc_shared_process(sh, inPtr, 1, n);
        (void)pl_pitch_detect_process(det, in + off, n, &res, &framePos);

        detArr[nDet].t = off + n;
        detArr[nDet].f0 = res.f0;
        detArr[nDet].conf = res.confidence;
        detArr[nDet].rms = res.rms;
        detArr[nDet].voiced = res.voiced;
        nDet++;

        kArr[nK].t = pl_lpc_shared_time(sh);
        kArr[nK].n = pl_lpc_shared_debug_k(sh, kArr[nK].k, order);
        nK++;

        off += n;
    }

    pl_lpc_shared_destroy(&sh);
    pl_pitch_detect_destroy(&det);

    if (!ok) {
        free(detArr);
        free(kArr);
        return 0;
    }
    *detOut = detArr;
    *nDetOut = nDet;
    *kOut = kArr;
    *nKOut = nK;
    return 1;
}

/* ---- Eine Mix-Stufe: ganze Datei durch die nackte Kette ---------------- */
static void dg_render(const float* in, long long nframes, double fs,
                      int order, double factor, double mix, int delay,
                      const DgDetFrame* det, long long nDet,
                      float* out)
{
    PL_LpcShared* sh;
    PL_Lpc* lpc;
    PL_PsolaVoice* ps;
    long long off = 0;
    float resid[DG_FRAME];
    float lpcOut[DG_FRAME];

    sh = pl_lpc_shared_create(1, fs, DG_FRAME);
    lpc = pl_lpc_create(1, fs, DG_FRAME);
    ps = pl_psola_voice_create(1, fs, DG_FRAME);
    if (sh == NULL || lpc == NULL || ps == NULL) {
        if (sh) pl_lpc_shared_destroy(&sh);
        if (lpc) pl_lpc_destroy(&lpc);
        if (ps) pl_psola_voice_destroy(&ps);
        memset(out, 0, (size_t)nframes * sizeof(float));
        return;
    }

    pl_lpc_shared_set_order(sh, order);
    pl_lpc_set_order(lpc, order);
    pl_lpc_attach_shared(lpc, sh);
    pl_lpc_shared_set_delay(sh, delay);
    pl_lpc_set_delay(lpc, delay);

    /* WICHTIG: pl_lpc_reset() setzt formantMix und factor auf Default (1.0).
     * Parameter deshalb NACH dem Reset setzen, sonst wirkt der Mix nicht. */
    pl_lpc_shared_reset(sh);
    pl_lpc_reset(lpc);
    pl_psola_voice_reset(ps);
    pl_lpc_set_formant_mix(lpc, mix);
    pl_lpc_set_factor(lpc, factor);
    pl_psola_voice_set_factor(ps, (float)factor);

    while (off < nframes) {
        const float* inPtr[1];
        float* resPtr[1];
        float* outPtr[1];
        int n = (int)((nframes - off) < DG_FRAME
                      ? (nframes - off) : DG_FRAME);
        float f0 = 0.0f;
        int di;
        float period;

        inPtr[0] = in + off;
        resPtr[0] = resid;
        outPtr[0] = lpcOut;

        pl_lpc_shared_process(sh, inPtr, 1, n);
        pl_lpc_analyze(lpc, inPtr, resPtr, 1, n);

        di = last_le_det(det, nDet, off + n);
        if (di >= 0 && det[di].voiced && det[di].f0 > 0.0f)
            f0 = det[di].f0;
        period = (f0 > 0.0f) ? (float)(fs / (double)f0) : 0.0f;
        pl_psola_voice_set_period(ps, period);
        pl_psola_voice_process(ps, (const float* const*)resPtr, outPtr, 1, n);

        pl_lpc_synthesize(lpc, (const float* const*)outPtr, resPtr, 1, n);

        {
            int j;
            for (j = 0; j < n; ++j)
                out[off + j] = resid[j];
        }

        off += (long long)n;
    }

    pl_lpc_shared_destroy(&sh);
    pl_lpc_destroy(&lpc);
    pl_psola_voice_destroy(&ps);
}

/* ---- CSV-Zeilen (pro Datei gesammelt, dann sortiert) ------------------ */
typedef struct {
    long long frame;
    double    factor;
    char*     line;
} DgRow;

static int cmp_row(const void* a, const void* b)
{
    const DgRow* ra = (const DgRow*)a;
    const DgRow* rb = (const DgRow*)b;
    if (ra->frame != rb->frame)
        return (ra->frame < rb->frame) ? -1 : 1;
    if (ra->factor < rb->factor) return -1;
    if (ra->factor > rb->factor) return 1;
    return 0;
}

typedef struct {
    long long pos;
    float     f0, conf, rms;
    int       status;
    double    fp;
    double    kexp[PL_LPC_ORDER];
    int       kexpN;
    double    hnrEin;
} DgFrameInfo;

/* Verarbeitet eine Datei; schreibt ihre fertigen CSV-Zeilen (in Datei-Reihen-
 * folge) nach `csv`. Rueckgabe = Anzahl geschriebener Datenzeilen, oder -1 bei
 * Fehler. `*failStatus` bekommt den WAV-Statuscode bei Ladefehler, sonst -1.
 * Diese Funktion schreibt NICHT nach stderr: die Ausgabe macht der Haupt-
 * thread, damit parallele Worker keine Zeilen mischen. */
static long long dg_process_file(const Options* opt, const char* path,
                                 FILE* csv, DgFft* fft, int lat,
                                 double half, int* failStatus)
{
    PlWav w;
    PlWavStatus st;
    DgDetFrame* det = NULL;
    DgKFrame* kArr = NULL;
    long long nDet = 0, nK = 0;
    float* out = NULL;
    DgFrameInfo* info = NULL;
    int nFrames = 0, f;
    long long written = 0;
    long long stride;
    long long preroll;
    double fhi = DG_FMAX_HZ;
    DgRow* rows = NULL;
    int capRows = 0, nRows = 0;
    double* hnr = NULL;
    double* praeg = NULL;
    int fi, mi;
    int failed = 0;

    if (failStatus != NULL)
        *failStatus = -1;
    memset(&w, 0, sizeof(w));
    st = pl_wav_load_mono(path, 48000, &w);
    if (st != PL_WAV_OK) {
        if (failStatus != NULL)
            *failStatus = (int)st;
        return -1;
    }
    if (w.frames < 2LL * DG_FRAME) {
        pl_wav_free(&w);
        return -1;
    }

    if (0.45 * DG_FS < fhi)
        fhi = 0.45 * DG_FS;

    if (!dg_analyze_input(w.samples, w.frames, DG_FS, opt->lpcOrder,
                          &det, &nDet, &kArr, &nK)) {
        pl_wav_free(&w);
        return -1;
    }

    stride = (long long)((double)opt->stride * DG_FS / 1000.0 + 0.5);
    if (stride < 1) stride = 1;
    preroll = (long long)(DG_PREROLL_SEC * DG_FS + 0.5);

    out = (float*)malloc((size_t)w.frames * sizeof(float));
    info = (DgFrameInfo*)calloc((size_t)(w.frames / stride + 2), sizeof(*info));
    if (out == NULL || info == NULL) {
        failed = 1;
        goto cleanup;
    }

    /* Frame-Raster + Status (einmal, faktorunabhaengig). */
    for (f = 0, fi = 0; f < w.frames; f += (int)stride, ++fi) {
        long long pos = f;
        int di = last_le_det(det, nDet, pos);
        DgFrameInfo* inf = &info[fi];
        inf->pos = pos;
        inf->f0 = (di >= 0) ? det[di].f0 : 0.0f;
        inf->conf = (di >= 0) ? det[di].conf : 0.0f;
        inf->rms = (di >= 0) ? det[di].rms : 0.0f;
        inf->status = DG_ST_OK;
        inf->fp = 0.0;
        inf->kexpN = 0;
        inf->hnrEin = 0.0;

        if (pos < preroll) {
            inf->status = DG_ST_PREROLL;
        } else if (di < 0 || !det[di].voiced || inf->f0 <= 0.0f) {
            inf->status = DG_ST_UNVOICED;
        } else if (inf->conf < DG_CONF_GATE) {
            inf->status = DG_ST_CONF;
        } else if (!dg_window_ok(pos + lat, w.frames, opt->windowSamples)
                   || !dg_window_ok(pos, w.frames, opt->windowSamples)) {
            inf->status = DG_ST_EDGE;
        }

        if (inf->status == DG_ST_OK) {
            /* k mit demselben Delay der Kette abgreifen (Zeitbezug wie
             * Forward-Filter): Analyse bei pos, weil das Fenster im Ausgang
             * bei pos+lat liegt. */
            int ki = last_le_k(kArr, nK, pos);
            if (ki < 0 || kArr[ki].n <= 0) {
                inf->status = DG_ST_NOFORMANT;
            } else {
                int cnt = kArr[ki].n;
                int j;
                if (!dg_formant_from_k(kArr[ki].k, cnt, DG_FS, &inf->fp))
                    inf->status = DG_ST_NOFORMANT;
                inf->kexpN = (opt->coefficients < cnt) ? opt->coefficients : cnt;
                for (j = 0; j < inf->kexpN; ++j)
                    inf->kexp[j] = kArr[ki].k[j];
            }
        }
        nFrames = fi + 1;
    }

    /* Eingangs-HNR je Frame (einmal). */
    for (fi = 0; fi < nFrames; ++fi) {
        DgFrameInfo* inf = &info[fi];
        if (inf->status != DG_ST_OK)
            continue;
        dg_psd_window(fft, w.samples, inf->pos);
        {
            double H, V;
            dg_hv(fft, (double)inf->f0, half, fhi, &H, &V);
            inf->hnrEin = 10.0 * log10((V + 1e-30) / (H + 1e-30));
        }
    }

    hnr = (double*)malloc((size_t)nFrames * (size_t)opt->nMixes * sizeof(double));
    praeg = (double*)malloc((size_t)nFrames * (size_t)opt->nMixes * sizeof(double));
    if (hnr == NULL || praeg == NULL) {
        failed = 1;
        goto cleanup;
    }

    /* Je Faktor: alle Mix-Stufen rendern und messen. */
    for (mi = 0; mi < opt->nFactors; ++mi) {
        double factor = opt->factors[mi];
        int mix;
        for (mix = 0; mix < opt->nMixes; ++mix) {
            int idx;
            dg_render(w.samples, w.frames, DG_FS, opt->lpcOrder, factor,
                      opt->mixes[mix], lat, det, nDet, out);
            for (fi = 0; fi < nFrames; ++fi) {
                DgFrameInfo* inf = &info[fi];
                long long pOut = inf->pos + lat;
                if (inf->status != DG_ST_OK)
                    continue;
                if (!dg_window_ok(pOut, w.frames, opt->windowSamples))
                    continue;
                dg_psd_window(fft, out, pOut);
                {
                    double H, V;
                    double fOut = (double)inf->f0 * factor;
                    dg_hv(fft, fOut, half, fhi, &H, &V);
                    idx = fi * opt->nMixes + mix;
                    hnr[idx] = 10.0 * log10((V + 1e-30) / (H + 1e-30));
                    praeg[idx] = dg_praeg(fft, inf->fp);
                }
            }
        }

        /* Optimum je Frame. */
        for (fi = 0; fi < nFrames; ++fi) {
            DgFrameInfo* inf = &info[fi];
            int optIdx = 0;
            double praegDelta = 0.0, hnrDelta = 0.0, optMix = 0.0;
            int mix;
            char line[2048];
            int off;
            DgRow* row;

            int status = inf->status;
            if (status == DG_ST_OK) {
                double h0 = hnr[fi * opt->nMixes + 0];
                double p0 = praeg[fi * opt->nMixes + 0];
                for (mix = 1; mix < opt->nMixes; ++mix) {
                    double hm = hnr[fi * opt->nMixes + mix];
                    double pm = praeg[fi * opt->nMixes + mix];
                    if ((hm - h0) <= opt->budgetDb
                        && pm >= praeg[fi * opt->nMixes + optIdx]
                                  + opt->plateauDb) {
                        optIdx = mix;
                    }
                }
                optMix = opt->mixes[optIdx];
                praegDelta = praeg[fi * opt->nMixes + optIdx] - p0;
                hnrDelta = hnr[fi * opt->nMixes + optIdx] - h0;
                /* Plausibilitaet: alles endlich? */
                if (!isfinite(hnr[fi * opt->nMixes + 0])
                    || !isfinite(praegDelta) || !isfinite(hnrDelta)) {
                    status = DG_ST_EDGE;
                }
            }

            off = snprintf(line, sizeof(line),
                "%s,%d,%lld,%.6f,%.4f,%.6f,%g",
                path, fi, inf->pos, (double)inf->f0, (double)inf->conf,
                (double)inf->rms, factor);
            {
                int j;
                for (j = 0; j < inf->kexpN; ++j)
                    off += snprintf(line + off, sizeof(line) - (size_t)off,
                                    ",%.6g", inf->kexp[j]);
                for (; j < opt->coefficients; ++j)
                    off += snprintf(line + off, sizeof(line) - (size_t)off,
                                    ",nan");
            }
            if (status == DG_ST_OK) {
                off += snprintf(line + off, sizeof(line) - (size_t)off,
                                ",%.6f,%.4f,%.6g,%.5f,%.5f,%s",
                                inf->hnrEin, inf->fp, optMix, praegDelta, hnrDelta,
                                dg_status_code(status));
            } else {
                off += snprintf(line + off, sizeof(line) - (size_t)off,
                                ",nan,%.4f,nan,nan,nan,%s",
                                inf->fp, dg_status_code(status));
            }
            (void)off;

            if (nRows == capRows) {
                int nc = (capRows == 0) ? 1024 : capRows * 2;
                DgRow* nr = (DgRow*)realloc(rows, (size_t)nc * sizeof(*nr));
                if (nr == NULL) { failed = 1; goto cleanup; }
                rows = nr;
                capRows = nc;
            }
            row = &rows[nRows++];
            row->frame = fi;
            row->factor = factor;
            row->line = strdup(line);
            if (row->line == NULL) { failed = 1; goto cleanup; }
        }
    }

    /* Sortiert nach (Frame, Faktor) schreiben. */
    if (nRows > 1)
        qsort(rows, (size_t)nRows, sizeof(DgRow), cmp_row);
    for (f = 0; f < nRows; ++f) {
        if (fputs(rows[f].line, csv) == EOF || fputc('\n', csv) == EOF) {
            failed = 1;
            goto cleanup;
        }
        written++;
    }

cleanup:
    if (rows != NULL) {
        int j;
        for (j = 0; j < nRows; ++j)
            free(rows[j].line);
        free(rows);
    }
    free(hnr);
    free(praeg);
    free(out);
    free(info);
    free(det);
    free(kArr);
    pl_wav_free(&w);
    if (failed)
        return -1;
    return written;
}

/* ---- Fortsetzungsdatei ------------------------------------------------- */
typedef struct {
    char*     path;
    long long size;
    long long mtime;
} DoneEntry;

typedef struct {
    DoneEntry* items;
    int count, cap;
} DoneList;

static int done_push(DoneList* d, const char* path, long long size,
                     long long mtime)
{
    if (d->count == d->cap) {
        int nc = (d->cap == 0) ? 64 : d->cap * 2;
        DoneEntry* ni = (DoneEntry*)realloc(d->items,
                                            (size_t)nc * sizeof(*ni));
        if (ni == NULL)
            return 0;
        d->items = ni;
        d->cap = nc;
    }
    d->items[d->count].path = strdup(path);
    if (d->items[d->count].path == NULL)
        return 0;
    d->items[d->count].size = size;
    d->items[d->count].mtime = mtime;
    d->count++;
    return 1;
}

static void done_free(DoneList* d)
{
    int i;
    for (i = 0; i < d->count; ++i)
        free(d->items[i].path);
    free(d->items);
    memset(d, 0, sizeof(*d));
}

static void done_load(DoneList* d, const char* donePath)
{
    FILE* f = fopen(donePath, "r");
    char line[8192];
    if (f == NULL)
        return;
    while (fgets(line, sizeof(line), f) != NULL) {
        char* p1;
        char* p2;
        char* p3;
        long long size, mtime;
        p1 = strchr(line, '\t');
        if (p1 == NULL) continue;
        *p1 = '\0';
        p2 = strchr(p1 + 1, '\t');
        if (p2 == NULL) continue;
        *p2 = '\0';
        p3 = strchr(p2 + 1, '\t');
        if (p3 == NULL) continue;
        *p3 = '\0';
        size = strtoll(p1 + 1, NULL, 10);
        mtime = strtoll(p2 + 1, NULL, 10);
        done_push(d, line, size, mtime);
    }
    fclose(f);
}

static int done_has(const DoneList* d, const char* path, long long size,
                    long long mtime)
{
    int i;
    for (i = 0; i < d->count; ++i) {
        if (strcmp(d->items[i].path, path) == 0
            && d->items[i].size == size
            && d->items[i].mtime == mtime)
            return 1;
    }
    return 0;
}

/* ---- CSV-Kopf ---------------------------------------------------------- */
static void dg_write_header(FILE* csv, const Options* opt, double half)
{
    int i;
    fprintf(csv, "# pitchlab dataset_gen v%s (WP-75)\n", DG_TOOL_VERSION);
    fprintf(csv, "# motor=%s lpc_order=%d coefficients=%d sample_rate=%.0f\n",
            opt->motor, opt->lpcOrder, opt->coefficients, DG_FS);
    fprintf(csv, "# mixes=");
    for (i = 0; i < opt->nMixes; ++i)
        fprintf(csv, "%s%g", (i ? "," : ""), opt->mixes[i]);
    fprintf(csv, "\n# factors=");
    for (i = 0; i < opt->nFactors; ++i)
        fprintf(csv, "%s%g", (i ? "," : ""), opt->factors[i]);
    fprintf(csv, "\n# budget_db=%.4f plateau_db=%.4f window_samples=%d "
                 "band_half_hz=%.4f\n",
            opt->budgetDb, opt->plateauDb, opt->windowSamples, half);
    fprintf(csv, "# hnr_ein/hnr_delta = 10*log10(V/H): V=Tal, H=Harmonische; "
                 "NEGATIV IST GUT (leises Tal). Nicht als H/N lesen.\n");
    fprintf(csv, "datei,frame,pos,f0,conf,rms,faktor,");
    for (i = 0; i < opt->coefficients; ++i)
        fprintf(csv, "k%d,", i + 1);
    fprintf(csv, "hnr_ein,f_p,opt_mix,praeg_delta,hnr_delta,status\n");
}

/* Standardwerte fuer Faktoren/Mixes, falls nicht uebergeben. */
static void dg_default_lists(Options* opt)
{
    static double defFactors[] = {
        0.5, 0.6, 0.75, 0.8, 0.9, 1.0, 1.12, 1.25, 1.5, 2.0, 3.0, 4.0
    };
    static double defMixes[] = {
        0.0, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 1.0
    };
    if (opt->nFactors == 0) {
        int n = (int)(sizeof(defFactors) / sizeof(defFactors[0]));
        opt->factors = (double*)malloc((size_t)n * sizeof(double));
        if (opt->factors != NULL) {
            memcpy(opt->factors, defFactors, (size_t)n * sizeof(double));
            opt->nFactors = n;
        }
    }
    if (opt->nMixes == 0) {
        int n = (int)(sizeof(defMixes) / sizeof(defMixes[0]));
        opt->mixes = (double*)malloc((size_t)n * sizeof(double));
        if (opt->mixes != NULL) {
            memcpy(opt->mixes, defMixes, (size_t)n * sizeof(double));
            opt->nMixes = n;
        }
    }
}

/* Prueft, ob die Mix-Liste mit 0 beginnt (Referenz). */
static int dg_mixes_ok(const Options* opt)
{
    if (opt->nMixes < 1)
        return 0;
    return fabs(opt->mixes[0]) <= 1e-12;
}

/* ---- Parallel-Verarbeitung (Datei-parallel) ---------------------------- */
/* Ein Datei-Job und ein Ergebnis-Slot je Listenindex. Jeder Worker haelt seine
 * EIGENEN DSP-Instanzen (Detektor, gemeinsame LPC-Analyse, Poly-Engine, FFT
 * werden in dg_process_file je Aufruf erzeugt und zerstoert) und den eigenen
 * DgFft. Geteilt ist nur Lesbares: Options, Dateiliste, done-Liste und die
 * vorberechnete Aktions-Tabelle. Der Hauptthread schreibt die Slots strikt in
 * Listenreihenfolge in die CSV; da jede Datei unabhaengig gerechnet wird (keine
 * Reduktion ueber Threads), ist die Ausgabe bei jedem --jobs-N byte-identisch
 * zu --jobs 1. */

enum { DG_ACTION_PROCESS = 0, DG_ACTION_SKIP, DG_ACTION_STATFAIL };
enum { DG_KIND_OK = 0, DG_KIND_SKIP, DG_KIND_FAIL, DG_KIND_STATFAIL };

typedef struct {
    int       action;
    long long size;
    long long mtime;
} DgJob;

typedef struct {
    int       filled;    /* 0 = offen, 1 = fertig */
    int       kind;
    long long rows;
    char*     text;      /* CSV-Text dieser Datei (Eigentum des Slots) */
    int       failCode;
    long long size;
    long long mtime;
} DgSlot;

typedef struct {
    const Options*  opt;
    StrList*        files;
    DgJob*          jobs;
    DgSlot*         slots;
    int             start, end, total;
    int             nextClaim;    /* naechster zu vergebender rel. Index */
    int             writeCursor;  /* naechster vom Hauptthread zu schreibender */
    int             window;       /* max. vorgelaufene Dateien (Speichergrenze) */
    int             stop;
    int             lat;
    double          half;
    pthread_mutex_t mtx;
    pthread_cond_t  cond;
} DgPool;

static int dg_resolve_jobs(int jobs)
{
    long n;
    if (jobs > 1)
        return jobs;
    if (jobs == 0) {
        n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n < 2)
            return 1;
        if (n > 64)
            n = 64;
        return (int)(n - 1);
    }
    return 1;
}

/* Einmalige, serielle Vorarbeit: stat + Fortsetzungs-/Duplikat-Erkennung.
 * Die done-Liste bleibt danach schreibgeschuetzt und fuer alle Worker nur
 * lesbar - kein gemeinsamer veraenderlicher Zustand. */
static void dg_precompute(const Options* opt, StrList* files,
                          int start, int end, DgJob* jobs,
                          const DoneList* done)
{
    int i, j;
    for (i = start; i < end; ++i) {
        const char* path = files->items[i];
        struct stat st;
        DgJob* job = &jobs[i - start];
        job->action = DG_ACTION_PROCESS;
        job->size = 0;
        job->mtime = 0;
        if (stat(path, &st) != 0) {
            job->action = DG_ACTION_STATFAIL;
            continue;
        }
        job->size = (long long)st.st_size;
        job->mtime = (long long)st.st_mtime;
        if (!opt->overwrite && done_has(done, path, job->size, job->mtime)) {
            job->action = DG_ACTION_SKIP;
            continue;
        }
        /* Gleiche Datei schon frueher in dieser Liste (gleiche Groesse/Zeit)?
         * Seriell wurde sie ueber done_push uebersprungen - hier genauso, damit
         * keine Zeilen doppelt entstehen. */
        for (j = start; j < i; ++j) {
            DgJob* prev = &jobs[j - start];
            if (prev->action != DG_ACTION_STATFAIL
                && prev->size == job->size && prev->mtime == job->mtime
                && strcmp(files->items[j], path) == 0) {
                job->action = DG_ACTION_SKIP;
                break;
            }
        }
    }
}

static void* dg_worker(void* arg)
{
    DgPool* p = (DgPool*)arg;
    DgFft fft;

    if (!dg_fft_init(&fft, p->opt->windowSamples, DG_FS)) {
        pthread_mutex_lock(&p->mtx);
        p->stop = 1;
        pthread_cond_broadcast(&p->cond);
        pthread_mutex_unlock(&p->mtx);
        return NULL;
    }

    for (;;) {
        int idx;
        DgJob* job;
        DgSlot* slot;
        int kind;
        long long rows = 0;
        char* text = NULL;
        int failCode = -1;

        pthread_mutex_lock(&p->mtx);
        for (;;) {
            if (p->stop || g_interrupt || p->nextClaim >= p->total) {
                pthread_mutex_unlock(&p->mtx);
                dg_fft_free(&fft);
                return NULL;
            }
            if (p->nextClaim - p->writeCursor < p->window) {
                idx = p->nextClaim++;
                break;
            }
            {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 100000000L;   /* 100 ms: Flag pruefen */
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                pthread_cond_timedwait(&p->cond, &p->mtx, &ts);
            }
        }
        pthread_mutex_unlock(&p->mtx);

        job = &p->jobs[idx];
        slot = &p->slots[idx];

        if (job->action == DG_ACTION_STATFAIL) {
            kind = DG_KIND_STATFAIL;
        } else if (job->action == DG_ACTION_SKIP) {
            kind = DG_KIND_SKIP;
        } else {
            char* buf = NULL;
            size_t len = 0;
            FILE* mem = open_memstream(&buf, &len);
            if (mem == NULL) {
                kind = DG_KIND_FAIL;
                failCode = -1;
            } else {
                rows = dg_process_file(p->opt, p->files->items[p->start + idx],
                                       mem, &fft, p->lat, p->half, &failCode);
                fclose(mem);   /* schliesst buf ab, setzt buf/len */
                if (rows < 0) {
                    kind = DG_KIND_FAIL;
                    free(buf);
                    buf = NULL;
                } else {
                    kind = DG_KIND_OK;
                    text = buf;
                }
            }
        }

        pthread_mutex_lock(&p->mtx);
        slot->kind = kind;
        slot->rows = rows;
        slot->text = text;
        slot->failCode = failCode;
        slot->size = job->size;
        slot->mtime = job->mtime;
        slot->filled = 1;
        pthread_cond_broadcast(&p->cond);
        pthread_mutex_unlock(&p->mtx);
    }
}

/* Hauptthread: gibt einen fertigen Slot aus (Reihenfolge = Listenreihenfolge). */
static void dg_emit_slot(const Options* opt, const char* path, DgSlot* slot,
                         FILE* csv, const char* donePath,
                         int* processed, int* failed, int* skipped,
                         long long* totalRows)
{
    switch (slot->kind) {
    case DG_KIND_STATFAIL:
        (*failed)++;
        break;
    case DG_KIND_SKIP:
        (*skipped)++;
        if (opt->verbose)
            fprintf(stderr, "pl_dataset_gen: skip (done): %s\n", path);
        break;
    case DG_KIND_FAIL:
        (*failed)++;
        if (slot->failCode > 0) {
            if (opt->verbose || opt->stats)
                fprintf(stderr, "pl_dataset_gen: %s -> %s (%s)\n", path,
                        pl_wav_status_code((PlWavStatus)slot->failCode),
                        pl_wav_status_text((PlWavStatus)slot->failCode));
        } else if (opt->stats) {
            fprintf(stderr, "pl_dataset_gen: Datei verworfen: %s\n", path);
        }
        break;
    default: {
        FILE* doneF;
        if (slot->text != NULL) {
            fputs(slot->text, csv);
            fflush(csv);
        }
        (*totalRows) += slot->rows;
        (*processed)++;
        doneF = fopen(donePath, "a");
        if (doneF != NULL) {
            fprintf(doneF, "%s\t%lld\t%lld\t%lld\n", path,
                    slot->size, slot->mtime, slot->rows);
            fclose(doneF);
        }
        if (opt->verbose)
            fprintf(stderr, "pl_dataset_gen: %s -> %lld Zeilen\n",
                    path, slot->rows);
        break;
    }
    }
    free(slot->text);
    slot->text = NULL;
}

/* ---- Renderlauf ueber alle Dateien ------------------------------------- */
static int run_render(Options* opt, StrList* files)
{
    FILE* csv;
    char* donePath;
    DoneList done;
    int start, end, processed = 0, failed = 0, skipped = 0;
    long long totalRows = 0;
    int lat, n, nJobs, total, k;
    double half;
    DgJob* jobs = NULL;
    DgSlot* slots = NULL;
    DgPool pool;
    pthread_t* threads = NULL;
    int interrupted = 0;
    struct sigaction sa;

    if (!dg_mixes_ok(opt)) {
        fprintf(stderr, "pl_dataset_gen: erste Mix-Stufe muss 0 sein.\n");
        return PL_EXIT_USAGE;
    }

    if (files->count > 1)
        qsort(files->items, (size_t)files->count, sizeof(char*), cmp_str);

    start = opt->offset;
    if (start < 0) start = 0;
    if (start > files->count) start = files->count;
    end = files->count;
    if (opt->limit > 0 && start + opt->limit < end)
        end = start + opt->limit;
    total = end - start;

    n = opt->windowSamples;
    half = dg_band_half_hz(n, DG_FS);
    lat = pl_psola_nominal_latency(DG_FS);
    nJobs = dg_resolve_jobs(opt->jobs);

    /* Auto-Kurve der Praegestaerke fuer die Datenerhebung aus. Der Wert ist
     * prozessweit, wird VOR dem Start der Threads gesetzt und danach nur noch
     * gelesen - daher threadsicher. */
    pl_lpc_set_auto_amount_enabled(0);

    memset(&done, 0, sizeof(done));
    donePath = (char*)malloc(strlen(opt->outPath) + 8);
    if (donePath == NULL) {
        pl_lpc_set_auto_amount_enabled(1);
        return PL_EXIT_IO;
    }
    sprintf(donePath, "%s.done", opt->outPath);

    {
        int writeHeader = opt->overwrite;
        struct stat st;
        if (!opt->overwrite && stat(opt->outPath, &st) == 0 && st.st_size > 0)
            writeHeader = 0;
        else
            writeHeader = 1;

        if (opt->overwrite) {
            csv = fopen(opt->outPath, "w");
            remove(donePath);
        } else {
            csv = fopen(opt->outPath, "a");
            done_load(&done, donePath);
        }
        if (csv == NULL) {
            fprintf(stderr, "pl_dataset_gen: CSV nicht schreibbar: %s (%s)\n",
                    opt->outPath, strerror(errno));
            free(donePath);
            done_free(&done);
            pl_lpc_set_auto_amount_enabled(1);
            return PL_EXIT_IO;
        }
        if (writeHeader)
            dg_write_header(csv, opt, half);
    }

    /* Signal-Handler: Strg-C/SIGTERM setzt nur ein Flag. Bereits fertige
     * Dateien werden im Hauptthread noch geschrieben und landen in <out>.done,
     * damit ein Neustart nicht alles wiederholt. */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = dg_on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    jobs = (DgJob*)calloc((size_t)(total > 0 ? total : 1), sizeof(DgJob));
    slots = (DgSlot*)calloc((size_t)(total > 0 ? total : 1), sizeof(DgSlot));
    threads = (pthread_t*)calloc((size_t)nJobs, sizeof(pthread_t));
    if (jobs == NULL || slots == NULL || threads == NULL) {
        fprintf(stderr, "pl_dataset_gen: Speicher fuer Worker fehlt.\n");
        free(jobs); free(slots); free(threads);
        fclose(csv);
        free(donePath);
        done_free(&done);
        pl_lpc_set_auto_amount_enabled(1);
        return PL_EXIT_IO;
    }

    dg_precompute(opt, files, start, end, jobs, &done);

    memset(&pool, 0, sizeof(pool));
    pool.opt = opt;
    pool.files = files;
    pool.jobs = jobs;
    pool.slots = slots;
    pool.start = start;
    pool.end = end;
    pool.total = total;
    pool.nextClaim = 0;
    pool.writeCursor = 0;
    pool.window = nJobs * 4 + 4;
    pool.stop = 0;
    pool.lat = lat;
    pool.half = half;
    pthread_mutex_init(&pool.mtx, NULL);
    pthread_cond_init(&pool.cond, NULL);

    for (k = 0; k < nJobs; ++k) {
        if (pthread_create(&threads[k], NULL, dg_worker, &pool) != 0)
            threads[k] = 0;
    }

    /* Hauptthread schreibt strikt in Listenreihenfolge. */
    {
        int r;
        for (r = 0; r < total; ++r) {
            DgSlot* slot = &slots[r];
            pthread_mutex_lock(&pool.mtx);
            while (!slot->filled && !g_interrupt && !pool.stop) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 100000000L;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += 1;
                    ts.tv_nsec -= 1000000000L;
                }
                pthread_cond_timedwait(&pool.cond, &pool.mtx, &ts);
            }
            if (!slot->filled) {
                pthread_mutex_unlock(&pool.mtx);
                interrupted = 1;
                break;
            }
            pool.writeCursor = r + 1;
            pthread_cond_broadcast(&pool.cond);
            pthread_mutex_unlock(&pool.mtx);
            dg_emit_slot(opt, files->items[start + r], slot, csv, donePath,
                         &processed, &failed, &skipped, &totalRows);
        }
    }

    /* Worker anhalten und einsammeln. */
    pthread_mutex_lock(&pool.mtx);
    pool.stop = 1;
    pthread_cond_broadcast(&pool.cond);
    pthread_mutex_unlock(&pool.mtx);
    for (k = 0; k < nJobs; ++k) {
        if (threads[k] != 0)
            pthread_join(threads[k], NULL);
    }

    /* Nach einem Abbruch: alle bereits fertigen Slots noch ausgeben (in
     * Reihenfolge), damit sie in der CSV und in <out>.done stehen. */
    if (interrupted) {
        int r;
        for (r = pool.writeCursor; r < total; ++r) {
            if (slots[r].filled)
                dg_emit_slot(opt, files->items[start + r], &slots[r], csv,
                             donePath, &processed, &failed, &skipped,
                             &totalRows);
        }
    }

    pthread_mutex_destroy(&pool.mtx);
    pthread_cond_destroy(&pool.cond);

    fclose(csv);
    free(donePath);
    done_free(&done);
    free(jobs);
    free(slots);
    free(threads);
    pl_lpc_set_auto_amount_enabled(1);

    if (opt->stats)
        fprintf(stderr,
            "pl_dataset_gen: %d Datei(en) verarbeitet, %d uebersprungen "
            "(done), %d verworfen, %lld CSV-Zeilen (%d Worker).\n",
            processed, skipped, failed, totalRows, nJobs);

    if (interrupted)
        return PL_EXIT_PARTIAL;
    if (processed == 0 && failed == 0 && skipped > 0)
        return PL_EXIT_OK;
    if (processed == 0)
        return PL_EXIT_NONE;
    if (failed > 0)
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

    dg_default_lists(&opt);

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
    } else {
        rc = run_render(&opt, &files);
    }

    strlist_free(&files);
    free(opt.factors);
    free(opt.mixes);
    return rc;
}
