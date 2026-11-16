/*
 * PitchLab - WP-75: Dataset-Generator, reiner Feature-Extraktor (Ist-Werte).
 *
 * STATUS DIESES STANDS
 *   Fertig:   Optionsflaeche, Dateiliste (--list/--dir/--recursive), WAV-
 *             Validierung ueber den eigenen Parser, --dry-run-Metadaten,
 *             --limit/--offset, Fortsetzungsdatei, Exitcodes, --stats.
 *             EXTRAKTION: pro Datei ein einziger Analyse-Durchlauf (Detektor
 *             und gemeinsame LPC-Analyse), je Frame die Ist-Werte
 *             f0/conf/rms und die ersten Reflexionskoeffizienten k1..kN.
 *             DATEI-PARALLELITAET (--jobs N): N pthread-Worker, je Datei eigene
 *             DSP-Instanzen; der Hauptthread schreibt strikt in Listenreihen-
 *             folge - die Ausgabe ist bei jedem N byte-identisch zu N=1.
 *
 * ---------------------------------------------------------------------------
 * KEIN RENDER, KEIN MESSEN
 * ---------------------------------------------------------------------------
 * Frueher lief hier eine ganze DSP-Kette (Whitening + PSOLA + Forward-Filter)
 * je Faktor und Mix-Stufe und daraus wurden HNR-/Praegungs-Messwerte gebildet.
 * Das ist ENTFALLEN. Es wird nur noch analysiert: Detektor liefert f0,
 * confidence und rms, die gemeinsame LPC-Analyse liefert den geglaetteten
 * Reflexionskoeffizienten-Vektor. Der Zielwert (welcher k-Satz zu welchem
 * Ziel-Pitch gehoert) entsteht spaeter in Python durch Paarung innerhalb einer
 * Aufnahme - deshalb steht im CSV KEIN f0_target.
 *
 * ---------------------------------------------------------------------------
 * CSV
 * ---------------------------------------------------------------------------
 *   # pitchlab dataset_gen v0.4 (WP-75 Feature-Extraktor)
 *   # lpc_order=64 coefficients=12
 *   datei,sr,frame,pos,f0,conf,rms,k1,...,k12,status
 *
 *   sr     = Samplerate der Datei in Hz, eigene Spalte je Zeile. Bewusst
 *            NICHT nur im Kopf: ein Lauf kann Dateien verschiedener Raten
 *            enthalten, und der Datensatz soll selbsterklaerend bleiben. So
 *            kann das Python-Skript nach Rate filtern, ohne den Lauf zu
 *            zerschneiden.
 *   pos    = Frame-Position in Samples (Zeitbezug; Python ordnet damit Frames
 *            innerhalb eines Tonleiter-Durchlaufs).
 *   status = Grundcode. Nur voicte Frames mit ausreichender Konfidenz und
 *            gueltigem k-Satz sind "ok"; alle anderen tragen ihren Grund und
 *            k1..kN = nan, damit "nichts gefunden" nicht wie "alles gut"
 *            aussieht.
 *
 * ---------------------------------------------------------------------------
 * ZEITBEZUG DER KOEFFIZIENTEN
 * ---------------------------------------------------------------------------
 * Der k-Vektor wird mit Zeitstempel gesammelt und je Frame mit demselben
 * Zeitbezug abgegriffen wie zuvor im Forward-Filter (Analyse zur Zeit pos, weil
 * das zugehoerige Ausgabefenster bei pos + Kettenlatenz liegt). Da hier nichts
 * gerendert wird, ist pos zugleich Analyse- und Exportzeitpunkt; der
 * Abgriff ueber den Zeitstempel bleibt aber erhalten und wichtig.
 *
 * ---------------------------------------------------------------------------
 * VORLAUF
 * ---------------------------------------------------------------------------
 * Das frueher noetige Verwerfen der ersten 250 ms war fuer die Einschwingzeit
 * der Kette gedacht. Die Kette gibt es nicht mehr. Die LPC-Analyse braucht nur
 * ihr eigenes Analysefenster (PL_LPC_WIN_SAMPLES = 2048 Samples), bis der
 * erste gueltige Satz vorliegt. Genau so viel (in Samples, nicht in ms) wird
 * verworfen; der Detektor nutzt mit 512 Samples @ 12 kHz dieselbe
 * Groessenordnung, seine ersten Frames sind also ohnehin noch nicht belastbar.
 * Bei 44,1 kHz sind 2048 Samples 46,4 ms, bei 96 kHz 21,3 ms - das ist
 * physikalisch korrekt, weil das Analysefenster in Samples definiert ist.
 *
 * ---------------------------------------------------------------------------
 * SAMPLERATE (dynamisch)
 * ---------------------------------------------------------------------------
 * Die Rate wird aus der WAV-Datei gelesen und ist die Wahrheit. Detektor und
 * gemeinsame LPC-Analyse werden mit GENAU dieser Rate initialisiert; es gibt
 * keine harte 48-kHz-Annahme und kein Resampling im Tool. Der Detektor leitet
 * seine Dezimation selbst aus der Rate ab (Ziel ~12 kHz Decimation: 4 @48k,
 * 4 @44,1k -> 11,025 kHz, 8 @96k), die LPC-Analyse bekommt die Rate direkt.
 * Es entstehen getrennte Datensaetze je Rate (das Netz wird spaeter je Host-
 * Rate trainiert).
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
#include "pl_pitch_detect.h"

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

#define DG_FRAME           ( 128 )   /* Hop von Detektor und LPC-Analyse */
/* Nur so viel Vorlauf, wie die LPC-Analyse fuer ihr Analysefenster braucht. */
#define DG_PREROLL_SAMPLES ( PL_LPC_WIN_SAMPLES )
#define DG_CONF_GATE       ( 0.7 )
#define DG_TOOL_VERSION    "0.4"
/* Eigener Ablehnungsgrund der CLI (kein PlWavStatus): Datei durch
 * --require-sr ausgefiltert. Nur fuer die Meldung, nicht im WAV-Parser. */
#define DG_FAIL_SR_FILTER  ( 1000 )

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
    int   stride;       /* Frame-Schritt in ms */
    int   requireSr;    /* 0 = jede Rate; sonst nur diese Rate extrahieren */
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

/* ---- Hilfe ------------------------------------------------------------- */
static void print_help(FILE* f)
{
    fprintf(f,
"pl_dataset_gen - WP-75 Feature-Extraktor (reine Ist-Werte)\n"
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
"  --require-sr N     Nur Dateien mit genau N Hz extrahieren (0 = jede Rate).\n"
"\n"
"AUSGABE\n"
"  --out <datei>      Ziel-CSV. Fortsetzungsdatei ist <out>.done.\n"
"  --overwrite        Vorhandene CSV/<out>.done ignorieren und neu beginnen.\n"
"  --dry-run          Nur zaehlen und Formate pruefen; keine CSV schreiben.\n"
"  --stats            Zusammenfassung (ok/verworfen/Gruende) ausgeben.\n"
"  --verbose          Je Datei eine Zeile ausgeben.\n"
"\n"
"EXTRAKTION (Defaults in Klammern)\n"
"  --lpc-order N      LPC-Ordnung 4..64 (64).\n"
"  --coefficients N   Anzahl exportierter Reflexionskoeffizienten (12).\n"
"  --stride N         Frame-Schritt in ms (4).\n"
"  --jobs N           Parallele Worker (Datei-parallel). 0 = Kerne-1 (1).\n"
"                     Die Ausgabe bleibt bei jedem N byte-identisch.\n"
"\n"
"  -h, --help         Diese Hilfe ausgeben.\n"
"\n"
"CSV-KOPF\n"
"  datei,sr,frame,pos,f0,conf,rms,k1,...,kN,status\n"
"  (sr = Samplerate der Datei in Hz; eigene Spalte je Zeile, damit ein Lauf\n"
"   gemischte Raten enthalten darf und der Datensatz selbsterklaerend bleibt)\n"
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
    opt->stride = 4;
    opt->jobs = 1;
    opt->lpcOrder = 64;
    opt->coefficients = 12;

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
        } else if (strcmp(a, "--require-sr") == 0) {
            if (val == NULL || !parse_int(val, &opt->requireSr)
                || opt->requireSr < 0) return 0;
            ++i;
        } else if (strcmp(a, "--jobs") == 0) {
            if (val == NULL || !parse_int(val, &opt->jobs) || opt->jobs < 0)
                return 0;
            ++i;
        } else if (strcmp(a, "--lpc-order") == 0) {
            if (val == NULL || !parse_int(val, &opt->lpcOrder)) return 0;
            ++i;
        } else if (strcmp(a, "--coefficients") == 0) {
            if (val == NULL || !parse_int(val, &opt->coefficients)) return 0;
            ++i;
        } else if (strcmp(a, "--stride") == 0) {
            if (val == NULL || !parse_int(val, &opt->stride)
                || opt->stride < 1) return 0;
            ++i;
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
        stt = pl_wav_load_mono(path, &w);
        used++;
        if (stt == PL_WAV_OK && opt->requireSr > 0
            && w.sampleRate != opt->requireSr) {
            /* Rate-Filter: Datei ist gueltig, wird aber bewusst uebersprungen
             * (nicht als WAV-Fehler, sondern als ausgefiltert gezaehlt). */
            st.rejected++;
            if (opt->verbose || opt->dryRun)
                printf("%s | status=SR_FILTER (Datei: %d Hz, --require-sr %d)\n",
                       path, w.sampleRate, opt->requireSr);
            pl_wav_free(&w);
            continue;
        }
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
/*  EXTRAKTION                                                              */
/* ======================================================================== */

enum {
    DG_ST_OK = 0,
    DG_ST_PREROLL,
    DG_ST_UNVOICED,
    DG_ST_CONF,
    DG_ST_NO_K,
    DG_ST_COUNT
};

static const char* dg_status_code(int s)
{
    switch (s) {
    case DG_ST_OK:       return "ok";
    case DG_ST_PREROLL:  return "preroll";
    case DG_ST_UNVOICED: return "unvoiced";
    case DG_ST_CONF:     return "conf_low";
    case DG_ST_NO_K:     return "no_k";
    default:             return "?";
    }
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
     * unberuehrt. Einmalige Nullung vor der Schleife macht aus dem Zufall eine
     * definierte Weitergabe: bis zur ersten Analyse 0, danach der jeweils
     * letzte gueltige Wert. */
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

/* Verarbeitet eine Datei; schreibt ihre fertigen CSV-Zeilen (in Datei-Reihen-
 * folge) nach `csv`. Rueckgabe = Anzahl geschriebener Datenzeilen, oder -1 bei
 * Fehler. `*failStatus` bekommt den WAV-Statuscode bei Ladefehler (oder
 * DG_FAIL_SR_FILTER bei --require-sr-Ausfilterung), sonst -1; `*actualRate` die
 * tatsaechliche Datei-Samplerate (nur bei SR-Filter, sonst 0). Diese Funktion
 * schreibt NICHT nach stderr: die Ausgabe macht der Haupt-
 * thread, damit parallele Worker keine Zeilen mischen. */
static long long dg_process_file(const Options* opt, const char* path,
                                 FILE* csv, int* failStatus, int* actualRate)
{
    PlWav w;
    PlWavStatus st;
    DgDetFrame* det = NULL;
    DgKFrame* kArr = NULL;
    long long nDet = 0, nK = 0;
    long long written = 0;
    long long stride;
    long long preroll;
    long long pos;
    int fi;

    if (failStatus != NULL)
        *failStatus = -1;
    if (actualRate != NULL)
        *actualRate = 0;
    memset(&w, 0, sizeof(w));
    st = pl_wav_load_mono(path, &w);
    if (st != PL_WAV_OK) {
        if (failStatus != NULL)
            *failStatus = (int)st;
        return -1;
    }
    /* Rate-Filter der CLI: Datei ist gueltig, wird aber bewusst nicht
     * extrahiert (kein WAV-Fehler, eigener Grundcode). */
    if (opt->requireSr > 0 && w.sampleRate != opt->requireSr) {
        if (actualRate != NULL)
            *actualRate = w.sampleRate;
        if (failStatus != NULL)
            *failStatus = DG_FAIL_SR_FILTER;
        pl_wav_free(&w);
        return -1;
    }
    if (w.frames < (long long)DG_PREROLL_SAMPLES) {
        pl_wav_free(&w);
        return -1;
    }

    if (!dg_analyze_input(w.samples, w.frames, (double)w.sampleRate,
                          opt->lpcOrder, &det, &nDet, &kArr, &nK)) {
        pl_wav_free(&w);
        return -1;
    }

    stride = (long long)((double)opt->stride * (double)w.sampleRate / 1000.0
                         + 0.5);
    if (stride < 1) stride = 1;
    preroll = (long long)DG_PREROLL_SAMPLES;

    for (pos = 0, fi = 0; pos < w.frames; pos += stride, ++fi) {
        int di = last_le_det(det, nDet, pos);
        float f0 = (di >= 0) ? det[di].f0 : 0.0f;
        float conf = (di >= 0) ? det[di].conf : 0.0f;
        float rms = (di >= 0) ? det[di].rms : 0.0f;
        int status = DG_ST_OK;
        double kexp[PL_LPC_ORDER];
        int kexpN = 0;
        int j;

        if (pos < preroll) {
            status = DG_ST_PREROLL;
        } else if (di < 0 || !det[di].voiced || f0 <= 0.0f) {
            status = DG_ST_UNVOICED;
        } else if (conf < DG_CONF_GATE) {
            status = DG_ST_CONF;
        } else {
            /* k mit demselben Zeitbezug wie zuvor (Analyse bei pos). */
            int ki = last_le_k(kArr, nK, pos);
            if (ki < 0 || kArr[ki].n <= 0) {
                status = DG_ST_NO_K;
            } else {
                int cnt = kArr[ki].n;
                kexpN = (opt->coefficients < cnt) ? opt->coefficients : cnt;
                for (j = 0; j < kexpN; ++j)
                    kexp[j] = kArr[ki].k[j];
            }
        }

        fprintf(csv, "%s,%d,%d,%lld,%.6f,%.4f,%.6f",
                path, w.sampleRate, fi, pos,
                (double)f0, (double)conf, (double)rms);
        for (j = 0; j < kexpN; ++j)
            fprintf(csv, ",%.6g", kexp[j]);
        for (; j < opt->coefficients; ++j)
            fprintf(csv, ",nan");
        fprintf(csv, ",%s\n", dg_status_code(status));
        written++;
    }

    free(det);
    free(kArr);
    pl_wav_free(&w);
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
static void dg_write_header(FILE* csv, const Options* opt)
{
    int i;
    fprintf(csv, "# pitchlab dataset_gen v%s (WP-75 Feature-Extraktor)\n",
            DG_TOOL_VERSION);
    /* Die Rate steht NICHT als Konstante im Kopf, sondern je Zeile in der
     * Spalte sr: ein Lauf darf gemischte Raten enthalten, und der Datensatz
     * bleibt selbsterklaerend. */
    fprintf(csv, "# lpc_order=%d coefficients=%d\n",
            opt->lpcOrder, opt->coefficients);
    fprintf(csv, "datei,sr,frame,pos,f0,conf,rms,");
    for (i = 0; i < opt->coefficients; ++i)
        fprintf(csv, "k%d,", i + 1);
    fprintf(csv, "status\n");
}

/* ---- Parallel-Verarbeitung (Datei-parallel) ---------------------------- */
/* Ein Datei-Job und ein Ergebnis-Slot je Listenindex. Jeder Worker haelt seine
 * EIGENEN DSP-Instanzen (Detektor und gemeinsame LPC-Analyse werden in
 * dg_process_file je Aufruf erzeugt und zerstoert). Geteilt ist nur Lesbares:
 * Options, Dateiliste, done-Liste und die vorberechnete Aktions-Tabelle. Der
 * Hauptthread schreibt die Slots strikt in Listenreihenfolge in die CSV; da
 * jede Datei unabhaengig gerechnet wird (keine Reduktion ueber Threads), ist
 * die Ausgabe bei jedem --jobs-N byte-identisch zu --jobs 1. */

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
    int       actualRate;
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

/* Einmalige, serielle Vorarbeit: stat + Fortsetzungs-/Duplikat-Erkennung. */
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

    for (;;) {
        int idx;
        DgJob* job;
        DgSlot* slot;
        int kind;
        long long rows = 0;
        char* text = NULL;
        int failCode = -1;
        int actualRate = 0;

        pthread_mutex_lock(&p->mtx);
        for (;;) {
            if (p->stop || g_interrupt || p->nextClaim >= p->total) {
                pthread_mutex_unlock(&p->mtx);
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
                                       mem, &failCode, &actualRate);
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
        slot->actualRate = actualRate;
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
        if (slot->failCode == DG_FAIL_SR_FILTER) {
            if (opt->verbose || opt->stats)
                fprintf(stderr, "pl_dataset_gen: %s -> SR_FILTER "
                        "(Datei: %d Hz, --require-sr %d)\n",
                        path, slot->actualRate, opt->requireSr);
        } else if (slot->failCode > 0) {
            if (opt->verbose || opt->stats) {
                fprintf(stderr, "pl_dataset_gen: %s -> %s (%s)\n", path,
                        pl_wav_status_code((PlWavStatus)slot->failCode),
                        pl_wav_status_text((PlWavStatus)slot->failCode));
            }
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

/* ---- Extraktionslauf ueber alle Dateien -------------------------------- */
static int run_extract(Options* opt, StrList* files)
{
    FILE* csv;
    char* donePath;
    DoneList done;
    int start, end, processed = 0, failed = 0, skipped = 0;
    long long totalRows = 0;
    int nJobs, total, k;
    DgJob* jobs = NULL;
    DgSlot* slots = NULL;
    DgPool pool;
    pthread_t* threads = NULL;
    int interrupted = 0;
    struct sigaction sa;

    if (files->count > 1)
        qsort(files->items, (size_t)files->count, sizeof(char*), cmp_str);

    start = opt->offset;
    if (start < 0) start = 0;
    if (start > files->count) start = files->count;
    end = files->count;
    if (opt->limit > 0 && start + opt->limit < end)
        end = start + opt->limit;
    total = end - start;

    nJobs = dg_resolve_jobs(opt->jobs);

    memset(&done, 0, sizeof(done));
    donePath = (char*)malloc(strlen(opt->outPath) + 8);
    if (donePath == NULL)
        return PL_EXIT_IO;
    sprintf(donePath, "%s.done", opt->outPath);

    {
        int writeHeader;
        struct stat st;
        if (opt->overwrite)
            writeHeader = 1;
        else if (stat(opt->outPath, &st) == 0 && st.st_size > 0)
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
            return PL_EXIT_IO;
        }
        if (writeHeader)
            dg_write_header(csv, opt);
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
        return PL_EXIT_USAGE;
    }

    memset(&files, 0, sizeof(files));
    if (opt.listPath != NULL) {
        if (!load_list_file(&files, opt.listPath)) {
            return PL_EXIT_IO;
        }
    } else {
        if (!scan_dir(&files, opt.dirPath, opt.recursive)) {
            strlist_free(&files);
            return PL_EXIT_IO;
        }
    }

    if (files.count == 0) {
        fprintf(stderr, "pl_dataset_gen: keine WAV-Dateien gefunden\n");
        strlist_free(&files);
        return PL_EXIT_NONE;
    }

    if (opt.dryRun) {
        rc = run_dry(&opt, &files);
    } else {
        rc = run_extract(&opt, &files);
    }

    strlist_free(&files);
    return rc;
}
