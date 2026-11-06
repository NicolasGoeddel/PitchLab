/*
 * PitchLab - Parameter-Vertrag (WP-21).
 *
 * Reines C11. Erzeugt aus dem Deskriptor (pl_params) eine Golden-Datei mit
 * IDs, Typen, Bereichen, Defaults, Schrittweiten, Automatisierbarkeit, Ziel
 * und Choice-Listen in Tabellenreihenfolge und vergleicht sie mit dem
 * eingecheckten Stand (tests/baseline/params_golden.txt).
 *
 * Damit wird jede Aenderung an IDs, Choice-Reihenfolge, Defaults, Bereichen
 * oder `automatable` sichtbar und muss bewusst committet werden.
 *
 * Regenerierung (explizit, gleiche Konvention wie die anderen Golden-Dateien):
 *   PL_UPDATE_BASELINES=1 ./pl_params_contract_test
 * Optional laesst sich mit PL_PARAMS_GOLDEN=<pfad> ein anderer Pfad setzen.
 *
 * Die Reihenfolge der Zeilen entspricht exakt pl_params_at(0..n-1); Kopfzeile
 * und Spaltenreihenfolge sind Teil des Formats (Formatversion 1).
 */
#include "pl_params.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PL_PARAMS_GOLDEN
#define PL_PARAMS_GOLDEN "tests/baseline/params_golden.txt"
#endif

#define PL_CONTRACT_FORMAT_VERSION 1
#define PL_CONTRACT_MAX_LINE 512
#define PL_CONTRACT_MAX_LINES 128
#define PL_CONTRACT_MAX_COLS 9

/* Spaltennamen (Reihenfolge = Format). */
static const char* const kColumns[PL_CONTRACT_MAX_COLS] = {
    "id", "typ", "min", "max", "default", "step", "automatable", "ziel",
    "choices"
};

static const char* const kHeader[] = {
    "# PitchLab Parameter-Vertrag (params_contract), Formatversion 1",
    "# Reihenfolge und IDs sind Vertrag; Aenderung nur mit Migration.",
    "# Spalten: id<TAB>typ<TAB>min<TAB>max<TAB>default<TAB>step"
    "<TAB>automatable<TAB>ziel<TAB>choices"
};
#define PL_HEADER_LINES ((int)(sizeof(kHeader) / sizeof(kHeader[0])))

static const char* type_name(PL_ParamType t)
{
    switch (t) {
    case PL_PARAM_FLOAT:  return "float";
    case PL_PARAM_INT:    return "int";
    case PL_PARAM_CHOICE: return "choice";
    case PL_PARAM_BOOL:   return "bool";
    }
    return "?";
}

static const char* target_name(PL_ParamTarget t)
{
    switch (t) {
    case PL_TARGET_ENGINE:          return "ENGINE";
    case PL_TARGET_POLY_ENGINE:     return "POLY_ENGINE";
    case PL_TARGET_DETECTOR:        return "DETECTOR";
    case PL_TARGET_CODEC:           return "CODEC";
    case PL_TARGET_REFERENCE_TRACK: return "REFERENCE_TRACK";
    case PL_TARGET_FACTOR_RESOLVER: return "FACTOR_RESOLVER";
    case PL_TARGET_GATE:            return "GATE";
    case PL_TARGET_CARRIER:         return "CARRIER";
    case PL_TARGET_MIDI_OUT:        return "MIDI_OUT";
    case PL_TARGET_UI_ONLY:         return "UI_ONLY";
    case PL_TARGET_UNKNOWN:         return "UNKNOWN";
    }
    return "?";
}

/* Zahlenformat: %g mit 10 signifikanten Stellen ist fuer die Deskriptorwerte
   exakt und reproduzierbar (keine Rundungsartefakte wie 0.0099999...). */
static void format_number(char* out, size_t n, double v)
{
    snprintf(out, n, "%.10g", v);
}

/* Baut eine Datenzeile fuer Parameter `index` aus dem Deskriptor. */
static int build_row(int index, char* out, size_t n)
{
    const PL_ParamDesc* d = pl_params_at(index);
    char mn[64], mx[64], df[64], st[64];
    char choices[256];
    int k;
    size_t used = 0;

    if (d == NULL)
        return -1;

    format_number(mn, sizeof mn, d->min);
    format_number(mx, sizeof mx, d->max);
    format_number(df, sizeof df, d->def);
    format_number(st, sizeof st, d->step);

    choices[0] = '\0';
    if (d->type == PL_PARAM_CHOICE && d->choices != NULL) {
        for (k = 0; k < d->nChoices; ++k) {
            if (k > 0)
                strncat(choices, ", ", sizeof choices - strlen(choices) - 1);
            strncat(choices, d->choices[k],
                    sizeof choices - strlen(choices) - 1);
        }
    } else {
        strcpy(choices, "-");
    }

    used = (size_t)snprintf(out, n, "%s\t%s\t%s\t%s\t%s\t%s\t%d\t%s\t%s",
                            d->id, type_name(d->type), mn, mx, df, st,
                            d->automatable ? 1 : 0,
                            target_name(pl_params_target((PL_ParamId)index)),
                            choices);
    if (used >= n)
        return -1;
    return 0;
}

static int write_golden(const char* path)
{
    FILE* f = fopen(path, "w");
    int i, count = pl_params_count();

    if (f == NULL) {
        printf("[FAIL] Golden nicht schreibbar: %s\n", path);
        return 1;
    }

    for (i = 0; i < PL_HEADER_LINES; ++i)
        fprintf(f, "%s\n", kHeader[i]);

    for (i = 0; i < count; ++i) {
        char row[PL_CONTRACT_MAX_LINE];
        if (build_row(i, row, sizeof row) != 0) {
            fclose(f);
            printf("[FAIL] Zeile fuer Parameter-Index %d zu lang\n", i);
            return 1;
        }
        fprintf(f, "%s\n", row);
    }

    if (fclose(f) != 0) {
        printf("[FAIL] Golden nicht schliessbar: %s\n", path);
        return 1;
    }

    printf("[OK] Golden geschrieben: %s (%d Parameter, Format %d)\n",
           path, count, PL_CONTRACT_FORMAT_VERSION);
    return 0;
}

/* Zerlegt eine Zeile an Tabs in bis zu max Felder. */
static int split_row(const char* line, char fields[][64], int max)
{
    int n = 0;
    const char* p = line;
    size_t len;

    while (n < max) {
        const char* tab = strchr(p, '\t');
        len = (tab != NULL) ? (size_t)(tab - p) : strlen(p);
        if (len >= 64)
            len = 63;
        memcpy(fields[n], p, len);
        fields[n][len] = '\0';
        ++n;
        if (tab == NULL)
            break;
        p = tab + 1;
    }
    return n;
}

/* Meldet, welches Feld einer Datenzeile abweicht. */
static void report_row_diff(int rowIndex, const char* exp, const char* got)
{
    char ef[PL_CONTRACT_MAX_COLS][64];
    char gf[PL_CONTRACT_MAX_COLS][64];
    int ne = split_row(exp, ef, PL_CONTRACT_MAX_COLS);
    int ng = split_row(got, gf, PL_CONTRACT_MAX_COLS);
    int n = (ne > ng) ? ne : ng;
    int i;

    printf("[FAIL] Parameter-Index %d (%s): Zeile weicht ab\n",
           rowIndex, ne > 0 ? ef[0] : "?");
    for (i = 0; i < n; ++i) {
        const char* e = (i < ne) ? ef[i] : "<fehlt>";
        const char* g = (i < ng) ? gf[i] : "<fehlt>";
        if (strcmp(e, g) != 0)
            printf("       Feld '%s': erwartet '%s', gefunden '%s'\n",
                   (i < PL_CONTRACT_MAX_COLS) ? kColumns[i] : "?", e, g);
    }
}

static int verify_golden(const char* path)
{
    FILE* f;
    char line[PL_CONTRACT_MAX_LINE];
    int lineno = 0;
    int failures = 0;
    int count = pl_params_count();
    int i;

    f = fopen(path, "r");
    if (f == NULL) {
        printf("[FAIL] Golden nicht lesbar: %s "
               "(Regenerieren mit PL_UPDATE_BASELINES=1)\n", path);
        return 1;
    }

    /* Kopfzeilen (Kommentare) pruefen. */
    for (i = 0; i < PL_HEADER_LINES; ++i) {
        if (fgets(line, sizeof line, f) == NULL) {
            printf("[FAIL] Golden endet vor der Kopfzeile %d\n", i + 1);
            fclose(f);
            return 1;
        }
        lineno++;
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, kHeader[i]) != 0) {
            printf("[FAIL] Kopfzeile %d weicht ab\n"
                   "       erwartet: %s\n"
                   "       gefunden: %s\n", i + 1, kHeader[i], line);
            ++failures;
        }
    }

    /* Datenzeilen in Tabellenreihenfolge. */
    for (i = 0; i < count; ++i) {
        char expected[PL_CONTRACT_MAX_LINE];

        if (fgets(line, sizeof line, f) == NULL) {
            printf("[FAIL] Golden endet vor Parameter-Index %d (%s)\n",
                   i, pl_params_at(i)->id);
            ++failures;
            break;
        }
        lineno++;
        line[strcspn(line, "\r\n")] = '\0';

        if (build_row(i, expected, sizeof expected) != 0) {
            printf("[FAIL] Zeile fuer Parameter-Index %d zu lang\n", i);
            ++failures;
            break;
        }
        if (strcmp(line, expected) != 0)
            report_row_diff(i, expected, line);
        if (strcmp(line, expected) != 0)
            ++failures;
    }

    /* Ueberzaehlige Zeilen sind ebenfalls eine Abweichung. */
    while (fgets(line, sizeof line, f) != NULL) {
        if (line[0] == '\0' || line[0] == '\n' || line[0] == '\r')
            continue;
        ++lineno;
        printf("[FAIL] Golden hat eine zusaetzliche Zeile %d: %s", lineno, line);
        ++failures;
        break;
    }

    fclose(f);
    return failures;
}

static const char* golden_path(void)
{
    const char* env = getenv("PL_PARAMS_GOLDEN");
    return (env != NULL && env[0] != '\0') ? env : PL_PARAMS_GOLDEN;
}

int main(void)
{
    const char* path = golden_path();
    const char* upd = getenv("PL_UPDATE_BASELINES");
    int failures;

    printf("params_contract: Start\n");
    printf("Deskriptor: %d Parameter, Formatversion %d\n",
           pl_params_count(), PL_CONTRACT_FORMAT_VERSION);
    printf("Golden    : %s\n", path);
    fflush(stdout);

    if (upd != NULL && strcmp(upd, "1") == 0)
        return write_golden(path) == 0 ? 0 : 1;

    failures = verify_golden(path);
    if (failures != 0) {
        printf("params_contract: FAIL (%d Befund(e))\n", failures);
        return 1;
    }

    printf("params_contract: PASS (%d Parameter identisch)\n",
           pl_params_count());
    return 0;
}
