#!/usr/bin/env python3
"""PitchLab - Parameterabgleich (Deskriptor vs. Doku vs. DPF-UI).

Quelle der Parameter-Wahrheit ist seit WP-20 der Deskriptor in
``src/core/pl_params.c`` (statische Tabelle ``kParams``). Die DPF-UI unter
``hosts/dpf`` zeichnet ihre Regler direkt aus diesem Deskriptor. Geprueft wird
fuer jeden Deskriptor-Eintrag:

* Bereich, Schrittweite und Default gegen die maschinenlesbare Tabelle in
  ``docs/PARAMETERS.md`` (Abschnitt "Parameter-Referenz"),
* Automatisierbarkeit im Code gegen die Doku,
* Choice-Reihenfolge im Code gegen die Doku (die DPF-Widgets lesen die Liste
  zur Laufzeit aus dem Deskriptor, sind also per Konstruktion kanonisch),
* Vollstaendigkeit in beide Richtungen (Code ohne Doku, Doku ohne Code),
* sowie die Bindung an ein UI-Control in der DPF-UI (U1-Pruefung).

Exit-Code 0 nur ohne Befund. Jeder nicht automatisch pruefbare Punkt wird als
eigener Befund "nicht pruefbar" mit Grund gemeldet (kein stilles Ueberspringen).
"""

import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))

PARAMS_C = os.path.join(ROOT, "src", "core", "pl_params.c")
PARAMS_H = os.path.join(ROOT, "src", "core", "pl_params.h")
DOCS = os.path.join(ROOT, "docs", "PARAMETERS.md")

# Die DPF-UI ist seit WP-106 in fokussierte Renderdateien geteilt. Nur diese
# sechs Dateien enthalten aktive Control-Bindungen; Help- und Preset-Dateien
# werden bewusst nicht gescannt.
DPF_UI_DIR = os.path.join(ROOT, "hosts", "dpf", "ui_lab")
DPF_UI_FILES = [
   os.path.join(DPF_UI_DIR, "PitchLabDpfUIControls.cpp"),
   os.path.join(DPF_UI_DIR, "PitchLabDpfUIChrome.cpp"),
   os.path.join(DPF_UI_DIR, "PitchLabDpfUIDeckCore.cpp"),
   os.path.join(DPF_UI_DIR, "PitchLabDpfUIDeckHarmony.cpp"),
   os.path.join(DPF_UI_DIR, "PitchLabDpfUIDeckHumanize.cpp"),
   os.path.join(DPF_UI_DIR, "PitchLabDpfUIDeckDetection.cpp"),
   os.path.join(DPF_UI_DIR, "PitchLabDpfUIDeckFreeze.cpp"),
]
DPF_CONTROL_SOURCE = os.path.join(DPF_UI_DIR, "PitchLabDpfUIControls.cpp")

# Marker des generierten Abschnitts in docs/PARAMETERS.md. Der Abschnitt wird
# von scripts/gen_parameters_doc.py erzeugt (WP-21); diese Marker sind auch
# dort die einzige Schnittstelle (gemeinsam genutztes Parsing/Format).
MARK_BEGIN = "<!-- BEGIN GENERATED -->"
MARK_END = "<!-- END GENERATED -->"

TYPE_TOKEN = {
    "PL_PARAM_FLOAT": "float",
    "PL_PARAM_INT": "int",
    "PL_PARAM_CHOICE": "choice",
    "PL_PARAM_BOOL": "bool",
}

CHAR_ARRAY_RE = re.compile(
    r"static\s+const\s+char\s*\*\s*const\s+(\w+)\s*\[\s*\]\s*=\s*\{([^}]*)\}")


def read(path):
    with open(path, "r", encoding="utf-8") as f:
        return f.read()


# ---------------------------------------------------------------------------
# Sehr kleiner, stringbewusster C++-Scanner (nur fuer make_unique-Bloecke).
# ---------------------------------------------------------------------------

def _skip_string(text, i):
    quote = text[i]
    i += 1
    while i < len(text):
        c = text[i]
        if c == "\\":
            i += 2
            continue
        if c == quote:
            return i + 1
        i += 1
    return i


def _strip_comments(text):
    """Entfernt //- und /* */-Kommentare stringbewusst."""
    out = []
    i = 0
    while i < len(text):
        c = text[i]
        if c in ("\"", "'"):
            j = _skip_string(text, i)
            out.append(text[i:j])
            i = j
            continue
        if text.startswith("//", i):
            j = text.find("\n", i)
            if j < 0:
                break
            i = j
            continue
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            if j < 0:
                break
            i = j + 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def find_matching(text, open_idx, open_ch="(", close_ch=")"):
    depth = 0
    i = open_idx
    while i < len(text):
        c = text[i]
        if c in ("\"", "'"):
            i = _skip_string(text, i)
            continue
        if c == open_ch:
            depth += 1
        elif c == close_ch:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def split_top_level(text):
    parts = []
    depth = 0
    start = 0
    i = 0
    while i < len(text):
        c = text[i]
        if c in ("\"", "'"):
            i = _skip_string(text, i)
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == "," and depth == 0:
            parts.append(text[start:i])
            start = i + 1
        i += 1
    parts.append(text[start:])
    return [p.strip() for p in parts]


def _parse_number(expr):
    expr = expr.strip()
    m = re.match(r"^([-+]?[0-9]+(?:\.[0-9]*)?(?:[eE][-+]?[0-9]+)?)[fFlLuU]*$",
                 expr)
    if m:
        return float(m.group(1))
    return None


def _extract_array_body(text, name):
    """Liefert den Inhalt von ``<name>[] = { ... }`` (ohne die Klammern)."""
    m = re.search(r"\b%s\s*\[\s*\]\s*=\s*\{" % re.escape(name), text)
    if m is None:
        return None
    open_idx = text.find("{", m.start())
    close_idx = find_matching(text, open_idx, "{", "}")
    if close_idx < 0:
        return None
    return text[open_idx + 1:close_idx]


def parse_choice_arrays(text):
    """Sammelt alle ``static const char* const NAME[] = { "..." };``."""
    out = {}
    for name, body in CHAR_ARRAY_RE.findall(text):
        out[name] = re.findall(r'"([^"]*)"', body)
    return out


def _iter_struct_entries(body):
    body = _strip_comments(body)
    entries = []
    i = 0
    while True:
        start = body.find("{", i)
        if start < 0:
            break
        end = find_matching(body, start, "{", "}")
        if end < 0:
            break
        entries.append(body[start + 1:end])
        i = end + 1
    return entries


def _iter_designated_entries(body):
    """Liefert ``(Enum-Symbol, Rumpf)`` je ``[PL_PARAM_X] = { ... }``.

    Der Designator steht in ``kParams`` VOR der Initialisierungsliste; nur so
    laesst sich das Enum-Symbol eindeutig einem Tabelleneintrag zuordnen.
    """
    body = _strip_comments(body)
    out = []
    for m in re.finditer(r"\[\s*(PL_PARAM_\w+)\s*\]\s*=\s*\{", body):
        open_idx = m.end() - 1
        end = find_matching(body, open_idx, "{", "}")
        if end < 0:
            break
        out.append((m.group(1), body[open_idx + 1:end]))
    return out


def parse_code_params(text, choice_arrays):
    """Liest die kanonische Deskriptor-Tabelle ``kParams`` aus pl_params.c."""
    body = _extract_array_body(text, "kParams")
    params = []
    if body is None:
        return params
    for enum_sym, entry in _iter_designated_entries(body):
        fields = split_top_level(entry)
        if len(fields) < 10:
            continue
        idm = re.findall(r'"([^"]*)"', fields[0])
        if not idm:
            continue
        pid = idm[0]
        type_short = TYPE_TOKEN.get(fields[2].strip(), fields[2].strip())
        auto_raw = fields[7].strip()
        param = {
            "id": pid,
            "enum": enum_sym,
            "type": type_short,
            "automatable": auto_raw not in ("0", "false", "PL_FALSE"),
            "min": _parse_number(fields[3]),
            "max": _parse_number(fields[4]),
            "step": _parse_number(fields[6]),
            "default": None,
            "choices": None,
            "default_index": None,
        }
        if type_short == "choice":
            sym = fields[8].strip()
            param["choices"] = choice_arrays.get(sym, [])
            idx = _parse_number(fields[5])
            if idx is not None:
                param["default_index"] = int(round(idx))
            elif ("PL_FNN_MODEL_COUNT + 1" in fields[5]
                  and param["choices"]):
                param["default_index"] = len(param["choices"]) - 1
            else:
                param["default_index"] = None
        elif type_short == "bool":
            dv = _parse_number(fields[5])
            param["default"] = (dv is not None and round(dv) == 1)
        else:
            param["default"] = _parse_number(fields[5])
        params.append(param)
    return params


# ---------------------------------------------------------------------------
# DPF-UI-Scan (WP-107). Quelle sind die Renderdateien unter hosts/dpf.
# ---------------------------------------------------------------------------

# Muster A: direkter Drawer-Aufruf mit PL_PARAM_-Symbol (66 Parameter).
DPF_PATTERN_A = [
    ("drawParamControl",
     re.compile(r"drawParamControl\s*\(\s*(PL_PARAM_\w+)")),
    ("drawLabeledSlider",
     re.compile(r"drawLabeledSlider\s*\([^;]*?,\s*(PL_PARAM_\w+)", re.S)),
    ("drawLabeledSegmented",
     re.compile(r"drawLabeledSegmented\s*\([^;]*?,\s*(PL_PARAM_\w+)", re.S)),
    ("drawLabeledCombo",
     re.compile(r"drawLabeledCombo\s*\([^;]*?,\s*(PL_PARAM_\w+)", re.S)),
]

# Muster B: statische Parameter-ID-Tabellen (z. B. kSlotParams[]), die in
# einem Control-Aufruf verwendet werden.
DPF_TABLE_DEF = re.compile(
    r"static\s+const\s+int\s+(\w+)\s*\[[^\]]*\]\s*=\s*\{([^}]*)\}", re.S)

# Muster C: indizierte Schleifen ueber zusammenhaengende Enum-Eintraege
# (z. B. PL_PARAM_STACK_SLOT_1 + i).
DPF_INDEX_LOOP = re.compile(r"\b(PL_PARAM_[A-Z0-9_]+?)_1\s*\+")

# Aufruf, der eine Parameter-ID-Tabelle tatsaechlich an ein Control bindet.
DPF_CONTROL_CALL = re.compile(
    r"(?:setParamValue|pl_params_at|ImGui::\w+)\s*\([^;]*\b")

# Symbole, die wie Parameter aussehen, aber Typen/Zaehler des Deskriptors sind.
NON_PARAM_SYMBOLS = {
    "PL_PARAM_FLOAT", "PL_PARAM_INT", "PL_PARAM_CHOICE", "PL_PARAM_BOOL",
    "PL_PARAM_COUNT",
}

# Kompakte Choice-Beschriftungen in der DPF-UI: Array -> Parameter-Symbol.
COMPACT_LABEL_PARAM = {
    "qbFormant": "PL_PARAM_FORMANT_MODE",
}

CHAR_LABEL_ARRAY = re.compile(
    r"static\s+const\s+char\s*\*\s*const\s+(\w+)\s*\[\s*(\d*)\s*\]\s*=\s*"
    r"\{([^}]*)\}", re.S)


def parse_stack_slot_count(header_text):
    """Liest PL_STACK_MAX_SLOTS aus pl_params.h (Fallback: None)."""
    m = re.search(r"#define\s+PL_STACK_MAX_SLOTS\s*\(\s*(\d+)\s*\)",
                  header_text)
    return int(m.group(1)) if m else None


def parse_dpf_bindings(texts, enum_to_id, slot_count, findings):
    """Liefert ``{id: (widget, datei)}`` der DPF-UI-Control-Bindungen.

    Erkannt werden die drei realen Bindungsmuster der DPF-UI:
      A) direkte Drawer-Aufrufe mit ``PL_PARAM_*``-Symbol,
      B) statische Parameter-ID-Tabellen in einem Control-Aufruf,
      C) indizierte Schleifen ``PL_PARAM_<PREFIX>_1 + i``.
    Jedes gefundene Symbol wird ueber ``enum_to_id`` auf die kanonische
    String-ID zurueckgefuehrt; unbekannte Symbole werden als Befund gemeldet.
    """
    found = []

    for path, text in texts.items():
        fname = os.path.basename(path)

        for widget, pat in DPF_PATTERN_A:
            for sym in pat.findall(text):
                found.append((sym, widget, fname))

        for m in DPF_TABLE_DEF.finditer(text):
            name, body = m.group(1), m.group(2)
            syms = re.findall(r"PL_PARAM_\w+", body)
            if not syms:
                continue
            tokens = [tok.strip() for tok in body.split(",") if tok.strip()]
            if not all(tok.startswith("PL_PARAM_") for tok in tokens):
                continue
            rest = text[m.end():]
            if not DPF_CONTROL_CALL.search(rest):
                continue
            if not re.search(
                    r"(?:setParamValue|pl_params_at|ImGui::\w+)\s*\([^;]*\b%s\b"
                    % re.escape(name), rest):
                continue
            for sym in syms:
                found.append((sym, "table:" + name, fname))

        for m in DPF_INDEX_LOOP.finditer(text):
            prefix = m.group(1)
            if slot_count is None:
                findings.append(
                    "%s: indizierte Parameter-Schleife '%s_1 + ...' nicht "
                    "pruefbar - PL_STACK_MAX_SLOTS in src/core/pl_params.h "
                    "nicht gefunden" % (fname, prefix))
                continue
            missing = ["%s_%d" % (prefix, i + 1)
                       for i in range(slot_count)
                       if "%s_%d" % (prefix, i + 1) not in enum_to_id]
            if missing:
                findings.append(
                    "%s: indizierte Parameter-Schleife '%s_1 + ...' deckt "
                    "%d Eintraege ab, im Deskriptor fehlen: %s"
                    % (fname, prefix, slot_count, ", ".join(missing)))
                continue
            for i in range(slot_count):
                found.append(("%s_%d" % (prefix, i + 1),
                              "index-loop:%s" % prefix, fname))

    bindings = {}
    for sym, widget, fname in found:
        if sym in NON_PARAM_SYMBOLS:
            continue
        pid = enum_to_id.get(sym)
        if pid is None:
            msg = ("DPF-UI: unbekanntes Parameter-Symbol '%s' (%s, %s)"
                   % (sym, fname, widget))
            if msg not in findings:
                findings.append(msg)
            continue
        bindings.setdefault(pid, (widget, fname))
    return bindings


def check_descriptor_driven_choices(control_text, findings):
    """Prueft, dass die DPF-Widgets ihre Choice-Liste aus dem Deskriptor lesen.

    Nur dann ist die Choice-Reihenfolge der UI per Konstruktion identisch zur
    Code-Wahrheit. Zusaetzlich werden kompakte Label-Arrays in ihrer Laenge
    gegen die Deskriptor-Choices geprueft.
    """
    for func, needle in (
            ("drawLabeledCombo", "d->choices"),
            ("drawLabeledSegmented", "d->choices"),
            ("drawParamControl", "drawLabeledSegmented"),
            ("drawParamControl", "drawLabeledCombo"),
            ("drawParamControl", "drawLabeledSlider")):
        sig = "void PitchLabDpfUI::%s(" % func
        start = control_text.find(sig)
        if start < 0:
            findings.append(
                "DPF-UI: Pflicht-Widget '%s' in PitchLabDpfUIControls.cpp "
                "nicht gefunden" % func)
            continue
        brace = control_text.find("{", start)
        end = find_matching(control_text, brace, "{", "}")
        if brace < 0 or end < 0:
            findings.append(
                "DPF-UI: Rumpf von '%s' nicht lesbar" % func)
            continue
        if needle not in control_text[brace:end]:
            findings.append(
                "DPF-UI: '%s' liest '%s' nicht - Choice-Reihenfolge waere "
                "nicht deskriptor-kanonisch" % (func, needle))


def check_compact_label_arrays(texts, choices_by_id, findings):
    """Prueft kompakte Label-Arrays gegen die Laenge der Deskriptor-Choices."""
    for path, text in texts.items():
        fname = os.path.basename(path)
        arrays = {}
        for m in CHAR_LABEL_ARRAY.finditer(text):
            name = m.group(1)
            declared = m.group(2)
            items = re.findall(r'"([^"]*)"', m.group(3))
            arrays[name] = (int(declared) if declared else len(items),
                            len(items))

        # drawLabeledSegmented(label, index, color, width, items, count):
        # Wird ein eigenes kompaktes Label-Array uebergeben, müssen dessen
        # Laenge und der uebergebene count zur Deskriptor-Choice-Liste passen.
        for m in re.finditer(
                r"drawLabeledSegmented\s*\(([^;]*?)\)\s*;", text, re.S):
            args = split_top_level(m.group(1))
            if len(args) < 6:
                continue
            sym = args[1].strip()
            arr = args[4].strip()
            cnt_raw = args[5].strip()
            if not re.match(r"^PL_PARAM_\w+$", sym) or arr not in arrays:
                continue
            choices = choices_by_id.get(sym)
            if choices is None:
                findings.append(
                    "%s: kompaktes Label-Array fuer unbekannten Parameter %s"
                    % (fname, sym))
                continue
            declared, items = arrays[arr]
            cnt = _parse_number(cnt_raw)
            if (declared != len(choices) or items != len(choices)
                    or cnt is None or int(round(cnt)) != len(choices)):
                findings.append(
                    "%s: kompaktes Label-Array '%s' (%d deklariert / %d "
                    "gefuellt, count=%s) passt nicht zu %s mit %d Choices"
                    % (fname, arr, declared, items, cnt_raw, sym,
                       len(choices)))

        for name, (declared, items) in arrays.items():
            sym = COMPACT_LABEL_PARAM.get(name)
            if sym is None:
                continue
            choices = choices_by_id.get(sym)
            if choices is None:
                findings.append(
                    "%s: kompaktes Label-Array '%s' verweist auf unbekannten "
                    "Parameter %s" % (fname, name, sym))
                continue
            if declared != len(choices) or items != len(choices):
                findings.append(
                    "%s: kompaktes Label-Array '%s' hat %d deklarierte / %d "
                    "gefuellte Eintraege, Deskriptor '%s' hat %d Choices"
                    % (fname, name, declared, items, sym, len(choices)))


def parse_doc_table(doc_text):
    """Liest die kanonische Parametertabelle. None, wenn Marker fehlen."""
    if MARK_BEGIN not in doc_text or MARK_END not in doc_text:
        return None
    segment = doc_text.split(MARK_BEGIN, 1)[1].split(MARK_END, 1)[0]
    rows = []
    for line in segment.splitlines():
        line = line.strip()
        if not line.startswith("|"):
            continue
        cells = [c.strip() for c in line.strip("|").split("|")]
        if len(cells) < 7:
            continue
        if cells[0].lower() == "id":
            continue
        if set(cells[0]) <= set("-: "):
            continue
        idm = re.search(r"`([^`]+)`", cells[0])
        pid = idm.group(1) if idm else cells[0]
        rows.append({
            "id": pid,
            "type": cells[1].strip().lower(),
            "range": cells[2],
            "step": cells[3],
            "default": cells[4],
            "automatable": cells[5].strip().lower(),
            "choices": cells[6],
        })
    return rows


def _parse_range(text):
    text = text.strip()
    if text in ("-", "", "\u2013"):
        return None
    parts = re.split(r"\s*\u2026\s*", text)
    if len(parts) != 2:
        return None
    lo = _parse_number(parts[0])
    hi = _parse_number(parts[1])
    if lo is None or hi is None:
        return None
    return lo, hi


def _bool_word(value):
    if value is True:
        return "yes"
    if value is False:
        return "no"
    return str(value)


def _close(a, b):
    return abs(a - b) <= 1e-6 + 1e-6 * max(abs(a), abs(b))


def _first_diff(a, b):
    for i in range(min(len(a), len(b))):
        if a[i] != b[i]:
            return i
    if len(a) != len(b):
        return min(len(a), len(b))
    return -1


def _fmt_choices(items):
    return ", ".join(items)


def main():
    try:
        params_text = read(PARAMS_C)
        params_h_text = read(PARAMS_H)
        control_text = read(DPF_CONTROL_SOURCE)
        ui_texts = {path: _strip_comments(read(path))
                    for path in DPF_UI_FILES}
        doc_text = read(DOCS)
    except OSError as e:
        print("FEHLER: %s" % e)
        return 2

    choice_arrays = parse_choice_arrays(params_text)
    code_params = parse_code_params(params_text, choice_arrays)
    doc_rows = parse_doc_table(doc_text)

    findings = []

    enum_to_id = {p["enum"]: p["id"] for p in code_params}
    choices_by_symbol = {p["enum"]: p["choices"] for p in code_params
                         if p["type"] == "choice"}
    slot_count = parse_stack_slot_count(params_h_text)
    bindings = parse_dpf_bindings(ui_texts, enum_to_id, slot_count, findings)
    check_descriptor_driven_choices(control_text, findings)
    check_compact_label_arrays(ui_texts, choices_by_symbol, findings)

    if not code_params:
        findings.append("Code: keine Parameter in kParams gefunden")

    if doc_rows is None:
        findings.append(
            "Doku: kanonische Tabelle fehlt (%s / %s in docs/PARAMETERS.md)"
            % (MARK_BEGIN, MARK_END))
        doc_rows = []

    doc_by_id = {}
    for row in doc_rows:
        if row["id"] in doc_by_id:
            findings.append("Doku: Parameter '%s' ist doppelt dokumentiert"
                            % row["id"])
        else:
            doc_by_id[row["id"]] = row

    code_by_id = {}
    for p in code_params:
        if p["id"] in code_by_id:
            findings.append("Code: Parameter '%s' ist doppelt registriert"
                            % p["id"])
        else:
            code_by_id[p["id"]] = p

    # --- Vollstaendigkeit: Code -> Doku -----------------------------------
    for p in code_params:
        if p["id"] not in doc_by_id:
            findings.append(
                "Parameter '%s': im Code registriert, aber in "
                "docs/PARAMETERS.md nicht dokumentiert" % p["id"])

    # --- Vollstaendigkeit: Doku -> Code -----------------------------------
    for row in doc_rows:
        if row["id"] not in code_by_id:
            findings.append(
                "Doku-Eintrag '%s' ohne zugehoerigen Code-Parameter"
                % row["id"])

    # --- Werteabgleich je Parameter ---------------------------------------
    for p in code_params:
        pid = p["id"]
        row = doc_by_id.get(pid)
        if row is None:
            continue

        if row["type"] != p["type"]:
            findings.append(
                "%s: Typ-Doku '%s' != Code '%s'"
                % (pid, row["type"], p["type"]))

        # Bereich + Schrittweite
        if p["type"] in ("float", "int"):
            doc_range = _parse_range(row["range"])
            if doc_range is None:
                findings.append(
                    "%s: Bereich nicht pruefbar - Doku-Wert '%s' ist als "
                    "'min … max' nicht lesbar" % (pid, row["range"]))
            elif p["min"] is None or p["max"] is None:
                findings.append(
                    "%s: Bereich nicht pruefbar - Code-Grenzen nicht "
                    "aufloesbar" % pid)
            else:
                if not (_close(doc_range[0], p["min"])
                        and _close(doc_range[1], p["max"])):
                    findings.append(
                        "%s: Bereich Doku [%s, %s] != Code [%s, %s]"
                        % (pid, doc_range[0], doc_range[1],
                           p["min"], p["max"]))

            doc_step = _parse_number(row["step"])
            if doc_step is None:
                findings.append(
                    "%s: Schrittweite nicht pruefbar - Doku-Wert '%s'"
                    % (pid, row["step"]))
            elif p["step"] is None:
                findings.append(
                    "%s: Schrittweite nicht pruefbar - Code-Wert fehlt" % pid)
            elif not _close(doc_step, p["step"]):
                findings.append(
                    "%s: Schrittweite Doku %s != Code %s"
                    % (pid, doc_step, p["step"]))

        # Default
        if p["type"] == "choice":
            if p["choices"] is None or p["default_index"] is None:
                findings.append(
                    "%s: Default nicht pruefbar - Code-Choice unvollstaendig"
                    % pid)
            elif not (0 <= p["default_index"] < len(p["choices"])):
                findings.append(
                    "%s: Default nicht pruefbar - Index %d ausserhalb der "
                    "Choice-Liste" % (pid, p["default_index"]))
            else:
                expected = p["choices"][p["default_index"]]
                if row["default"] != expected:
                    findings.append(
                        "%s: Default Doku '%s' != Code '%s'"
                        % (pid, row["default"], expected))
        elif p["type"] == "bool":
            expected = "true" if p["default"] else "false"
            if row["default"].strip().lower() != expected:
                findings.append(
                    "%s: Default Doku '%s' != Code '%s'"
                    % (pid, row["default"], expected))
        else:
            doc_default = _parse_number(row["default"])
            if doc_default is None or p["default"] is None:
                findings.append(
                    "%s: Default nicht pruefbar - Doku '%s' / Code '%s'"
                    % (pid, row["default"], p["default"]))
            elif not _close(doc_default, float(p["default"])):
                findings.append(
                    "%s: Default Doku %s != Code %s"
                    % (pid, doc_default, p["default"]))

        # Automatable
        if row["automatable"] not in ("yes", "no"):
            findings.append(
                "%s: Automatisierbarkeit nicht pruefbar - Doku-Wert '%s'"
                % (pid, row["automatable"]))
        else:
            expected = _bool_word(p["automatable"])
            if row["automatable"] != expected:
                findings.append(
                    "%s: Automatisierbarkeit Doku '%s' != Code '%s'"
                    % (pid, row["automatable"], expected))

        # Choice-Reihenfolge: Code vs. Doku
        if p["type"] == "choice":
            if p["choices"] is None:
                findings.append(
                    "%s: Choice-Reihenfolge nicht pruefbar - Code-Liste fehlt"
                    % pid)
            else:
                doc_choices = [c.strip() for c in row["choices"].split(",")
                               if c.strip() not in ("", "-")]
                if not doc_choices:
                    findings.append(
                        "%s: Choice-Reihenfolge nicht pruefbar - Doku-Liste "
                        "fehlt" % pid)
                else:
                    idx = _first_diff(p["choices"], doc_choices)
                    if idx >= 0:
                        findings.append(
                            "%s: Choice-Reihenfolge Code vs. Doku weicht am "
                            "Index %d ab (Code='%s', Doku='%s')"
                            % (pid, idx,
                               p["choices"][idx] if idx < len(p["choices"]) else "<fehlt>",
                               doc_choices[idx] if idx < len(doc_choices) else "<fehlt>"))

            # Choice-Reihenfolge: Code vs. DPF-UI
            # Die DPF-Widgets holen die Liste zur Laufzeit aus dem Deskriptor
            # (pl_params_at(index)->choices / d->nChoices); die Reihenfolge ist
            # damit per Konstruktion identisch. Geprueft wird nur, dass ein
            # Control gebunden ist (check_descriptor_driven_choices belegt,
            # dass die Widgets wirklich aus d->choices lesen).
            if pid not in bindings:
                findings.append(
                    "%s: Choice-Reihenfolge nicht pruefbar - kein DPF-UI-"
                    "Control gebunden" % pid)

    # --- UI-Bindung (U1) --------------------------------------------------
    for p in code_params:
        if p["id"] not in bindings:
            findings.append(
                "Parameter '%s': kein DPF-UI-Control gebunden"
                % p["id"])
    for pid in bindings:
        if pid not in code_by_id:
            findings.append(
                "UI-Bindung '%s' ohne zugehoerigen Code-Parameter" % pid)

    # --- Ausgabe ----------------------------------------------------------
    print("PitchLab Parameterabgleich "
          "(Code <-> docs/PARAMETERS.md <-> DPF-UI)")
    print("Code-Parameter      : %d" % len(code_params))
    print("Doku-Eintraege      : %d" % len(doc_rows))
    print("UI-Bindungen        : %d" % len(bindings))
    print("")
    print("ERGEBNIS-ZUSAMMENFASSUNG: %d Parameter geprueft, %d Befunde"
          % (len(code_params), len(findings)))
    if findings:
        print("")
        for f in findings:
            print("  - %s" % f)
        print("")
        print("ERGEBNIS: FAIL - %d Befund(e)" % len(findings))
        return 1

    print("ERGEBNIS: PASS - %d Parameter geprueft, 0 Befunde"
          % len(code_params))
    return 0


if __name__ == "__main__":
    sys.exit(main())
