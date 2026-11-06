#!/usr/bin/env python3
"""PitchLab - Doku-Generator fuer die Parameter-Referenz (WP-21).

Quelle der Wahrheit ist der Deskriptor in ``src/core/pl_params.c`` (statische
Tabelle ``kParams`` + ``kTargets``). Dieses Skript erzeugt daraus den
maschinenlesbaren Abschnitt in ``docs/PARAMETERS.md``.

Der generierte Abschnitt ist durch die Marker ``<!-- BEGIN GENERATED -->`` und
``<!-- END GENERATED -->`` eingegrenzt; **nur** dieser Bereich wird ersetzt.
Der Fliesstext ausserhalb bleibt unangetastet.

Aufruf:
    python3 scripts/gen_parameters_doc.py            # schreibt die Doku
    python3 scripts/gen_parameters_doc.py --check    # nur pruefen (ctest)

``--check`` schreibt die neu erzeugte Doku in eine temporaere Datei und
vergleicht sie mit dem eingecheckten Stand. Bei Abweichung: Exitcode 1 mit
Hinweis, den Generator auszufuehren.

Das Parsing wird mit ``tests/ui_param_coverage.py`` geteilt (keine doppelte
Deskriptor-Interpretation); es werden keine externen Abhaengigkeiten benutzt.
Die Ausgabe ist deterministisch: reine Funktion der Deskriptor-Quelle.
"""

import importlib.util
import os
import re
import sys
import tempfile

# Kein __pycache__ im Quellbaum (der gemeinsame Parser wird importiert).
sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
TESTS = os.path.join(ROOT, "tests")

PARAMS_C = os.path.join(ROOT, "src", "core", "pl_params.c")
DOCS = os.path.join(ROOT, "docs", "PARAMETERS.md")

FORMAT_VERSION = 1


def _load_shared_parser():
    """Laedt tests/ui_param_coverage.py als Modul (gemeinsames Parsing)."""
    path = os.path.join(TESTS, "ui_param_coverage.py")
    spec = importlib.util.spec_from_file_location("pl_ui_param_coverage", path)
    if spec is None or spec.loader is None:
        raise RuntimeError("gemeinsamer Parser nicht ladbar: %s" % path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


cov = _load_shared_parser()

MARK_BEGIN = cov.MARK_BEGIN
MARK_END = cov.MARK_END


# ---------------------------------------------------------------------------
# Deskriptor-Parsing (nutzt die gemeinsamen Helfer aus ui_param_coverage.py)
# ---------------------------------------------------------------------------

def parse_designators(params_text):
    """Liefert [(PL_PARAM_..., id), ...] in Tabellenreihenfolge."""
    body = cov._extract_array_body(params_text, "kParams")
    if body is None:
        return []
    out = []
    for m in re.finditer(r"\[\s*(PL_PARAM_\w+)\s*\]\s*=\s*\{", body):
        open_idx = m.end() - 1
        end = cov.find_matching(body, open_idx, "{", "}")
        if end < 0:
            continue
        entry = body[open_idx + 1:end]
        idm = re.findall(r'"([^"]*)"', entry)
        out.append((m.group(1), idm[0] if idm else None))
    return out


def parse_targets(params_text):
    """Liefert {PL_PARAM_...: Zielname} aus ``kTargets``."""
    m = re.search(r"\bkTargets\s*\[[^\]]*\]\s*=\s*\{", params_text)
    if m is None:
        return {}
    open_idx = params_text.find("{", m.start())
    close_idx = cov.find_matching(params_text, open_idx, "{", "}")
    if close_idx < 0:
        return {}
    body = cov._strip_comments(params_text[open_idx + 1:close_idx])
    out = {}
    for enum_sym, target in re.findall(
            r"\[\s*(PL_PARAM_\w+)\s*\]\s*=\s*(PL_TARGET_\w+)", body):
        out[enum_sym] = target[len("PL_TARGET_"):]
    return out


def _fmt_num(value, is_int):
    """Zahlformat der Doku (deterministisch, ohne Rundungsartefakte)."""
    if value is None:
        return "-"
    if is_int:
        return "%d" % int(round(value))
    if abs(value - round(value)) < 1e-12:
        return "%.1f" % value
    return "%.10g" % value


def _fmt_range(param):
    if param["type"] in ("float", "int"):
        is_int = param["type"] == "int"
        return "%s \u2026 %s" % (_fmt_num(param["min"], is_int),
                                 _fmt_num(param["max"], is_int))
    return "-"


def _fmt_step(param):
    if param["type"] in ("float", "int"):
        return _fmt_num(param["step"], param["type"] == "int")
    return "-"


def _fmt_default(param):
    if param["type"] == "choice":
        choices = param["choices"] or []
        idx = param["default_index"]
        if idx is not None and 0 <= idx < len(choices):
            return choices[idx]
        return "-"
    if param["type"] == "bool":
        return "true" if param["default"] else "false"
    return _fmt_num(param["default"], param["type"] == "int")


def _fmt_choices(param):
    if param["type"] != "choice" or not param["choices"]:
        return "-"
    return ", ".join(param["choices"])


def build_rows(params_text):
    """Erzeugt die Tabellenzeilen (eine je Deskriptor-Eintrag)."""
    choice_arrays = cov.parse_choice_arrays(params_text)
    params = cov.parse_code_params(params_text, choice_arrays)
    designators = parse_designators(params_text)
    targets = parse_targets(params_text)

    if not params:
        raise RuntimeError("keine Parameter in kParams gefunden")
    if len(designators) != len(params):
        raise RuntimeError(
            "Designator-/Tabellenlaenge ungleich (%d vs. %d)"
            % (len(designators), len(params)))

    rows = []
    for (enum_sym, designator_id), param in zip(designators, params):
        if designator_id is not None and designator_id != param["id"]:
            raise RuntimeError(
                "Designator %s bindet '%s', Tabelle sagt '%s'"
                % (enum_sym, designator_id, param["id"]))
        target = targets.get(enum_sym, "UNKNOWN")
        rows.append(
            "| `%s` | %s | %s | %s | %s | %s | %s | %s |"
            % (param["id"], param["type"], _fmt_range(param),
               _fmt_step(param), _fmt_default(param),
               "ja" if param["automatable"] else "nein",
               _fmt_choices(param), target))
    return rows


def build_section(rows):
    lines = [
        MARK_BEGIN,
        "<!-- Erzeugt von scripts/gen_parameters_doc.py "
        "(Formatversion %d) - NICHT von Hand bearbeiten. -->" % FORMAT_VERSION,
        "<!-- Reihenfolge und IDs sind Vertrag; Aenderung nur mit Migration. -->",
        "<!-- Default: bei choice der Name, bei bool true/false, sonst Zahl. -->",
        "",
        "| ID | Typ | Bereich | Schritt | Default | Automatisierbar | "
        "Choices | Ziel |",
        "|---|---|---|---|---|---|---|---|",
    ]
    lines.extend(rows)
    lines.append(MARK_END)
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# Datei-Ein-/Ausgabe
# ---------------------------------------------------------------------------

def read_text(path):
    with open(path, "r", encoding="utf-8") as f:
        return f.read()


def write_text(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def replace_section(doc_text, section):
    if MARK_BEGIN not in doc_text or MARK_END not in doc_text:
        raise RuntimeError(
            "Marker %s / %s fehlen in docs/PARAMETERS.md"
            % (MARK_BEGIN, MARK_END))
    start = doc_text.index(MARK_BEGIN)
    end = doc_text.index(MARK_END, start) + len(MARK_END)
    tail = doc_text[end:]
    if tail.startswith("\n"):
        tail = tail[1:]
    return doc_text[:start] + section + tail


def first_difference_line(a, b):
    al = a.splitlines()
    bl = b.splitlines()
    for i in range(max(len(al), len(bl))):
        left = al[i] if i < len(al) else "<fehlt>"
        right = bl[i] if i < len(bl) else "<fehlt>"
        if left != right:
            return i + 1, left, right
    return 0, "", ""


def main(argv):
    check_only = "--check" in argv[1:]

    try:
        params_text = read_text(PARAMS_C)
        doc_text = read_text(DOCS)
        rows = build_rows(params_text)
        section = build_section(rows)
        new_doc = replace_section(doc_text, section)
    except (OSError, RuntimeError) as e:
        print("FEHLER: %s" % e)
        return 2

    if not check_only:
        write_text(DOCS, new_doc)
        print("PARAMETERS.md aktualisiert: %d Parameter (Formatversion %d)"
              % (len(rows), FORMAT_VERSION))
        return 0

    # Pruefmodus: neu erzeugte Doku in eine temporaere Datei schreiben und mit
    # dem eingecheckten Stand vergleichen.
    tmpdir = tempfile.mkdtemp(prefix="pl_params_doc_")
    tmp_path = os.path.join(tmpdir, "PARAMETERS.md")
    try:
        write_text(tmp_path, new_doc)
        generated = read_text(tmp_path)
        committed = read_text(DOCS)
    except OSError as e:
        print("FEHLER: %s" % e)
        return 2

    if generated == committed:
        print("parameters_doc_up_to_date: PASS (%d Parameter, Formatversion %d)"
              % (len(rows), FORMAT_VERSION))
        return 0

    line_no, exp, got = first_difference_line(committed, generated)
    print("parameters_doc_up_to_date: FAIL - docs/PARAMETERS.md weicht vom "
          "Deskriptor ab.")
    if line_no > 0:
        print("  erste Abweichung in Zeile %d" % line_no)
        print("  eingecheckt : %s" % exp)
        print("  erzeugt     : %s" % got)
    print("  Bitte 'scripts/gen_parameters_doc.py' ausfuehren.")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
