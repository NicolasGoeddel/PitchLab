#!/usr/bin/env python3
"""PitchLab - Parameterabgleich (Deskriptor vs. Doku vs. Editor).

Quelle der Parameter-Wahrheit ist seit WP-20 der Deskriptor in
``src/core/pl_params.c`` (statische Tabelle ``kParams``); ``createParameterLayout()``
erzeugt das JUCE-Layout daraus. Geprueft wird fuer jeden Deskriptor-Eintrag:

* Bereich, Schrittweite und Default gegen die maschinenlesbare Tabelle in
  ``docs/PARAMETERS.md`` (Abschnitt "Parameter-Referenz"),
* Automatisierbarkeit (``withAutomatable(false)`` im Code) gegen die Doku,
* Choice-Reihenfolge im Code gegen die Editor-Strings und die Doku,
* Vollstaendigkeit in beide Richtungen (Code ohne Doku, Doku ohne Code),
* sowie die Bindung an ein UI-Control im Editor (bisherige U1-Pruefung).

Exit-Code 0 nur ohne Befund. Jeder nicht automatisch pruefbare Punkt wird als
eigener Befund "nicht pruefbar" mit Grund gemeldet (kein stilles Ueberspringen).
"""

import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
SRC = os.path.join(ROOT, "src")

PARAMS_C = os.path.join(SRC, "core", "pl_params.c")
EDITOR = os.path.join(SRC, "gui", "PluginEditor.cpp")
DOCS = os.path.join(ROOT, "docs", "PARAMETERS.md")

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


def parse_code_params(text, choice_arrays):
    """Liest die kanonische Deskriptor-Tabelle ``kParams`` aus pl_params.c."""
    body = _extract_array_body(text, "kParams")
    params = []
    if body is None:
        return params
    for entry in _iter_struct_entries(body):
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
            param["default_index"] = (
                int(round(idx)) if idx is not None else None)
        elif type_short == "bool":
            dv = _parse_number(fields[5])
            param["default"] = (dv is not None and round(dv) == 1)
        else:
            param["default"] = _parse_number(fields[5])
        params.append(param)
    return params


def parse_editor(text):
    """Liefert (Bindungen id->control, Item-Listen control->[...],
    Deskriptor-Listen control->parameter-id).

    ``descriptor_items`` erfasst Controls, deren Eintraege direkt aus dem
    Deskriptor stammen (``addItemList(descriptorChoiceItems("id"), 1)``, WP-21).
    Deren Choice-Reihenfolge ist per Konstruktion identisch zur Code-Wahrheit.
    """
    bindings = {}
    pat = re.compile(
        r'std::make_unique<\s*(\w+)\s*>\s*\(\s*processorRef\.parameters\s*,'
        r'\s*"([^"]+)"\s*,\s*(\w+)\s*\)')
    for ctl_type, pid, ctl_var in pat.findall(text):
        bindings[pid] = (ctl_type, ctl_var)

    items = {}
    ipat = re.compile(
        r"\b(\w+)\s*\.addItemList\s*\(\s*juce::StringArray\s*\{([^}]*)\}")
    for ctl_var, body in ipat.findall(text):
        items[ctl_var] = re.findall(r'"([^"]*)"', body)

    descriptor_items = {}
    dpat = re.compile(
        r'\b(\w+)\s*\.addItemList\s*\(\s*descriptorChoiceItems\s*\(\s*'
        r'"([^"]+)"\s*\)')
    for ctl_var, pid in dpat.findall(text):
        descriptor_items[ctl_var] = pid
    return bindings, items, descriptor_items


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
        return "ja"
    if value is False:
        return "nein"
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
        ed_text = read(EDITOR)
        doc_text = read(DOCS)
    except OSError as e:
        print("FEHLER: %s" % e)
        return 2

    choice_arrays = parse_choice_arrays(params_text)
    code_params = parse_code_params(params_text, choice_arrays)
    bindings, editor_items, descriptor_items = parse_editor(ed_text)
    doc_rows = parse_doc_table(doc_text)

    findings = []

    if not code_params:
        findings.append("Code: keine Parameter in createParameterLayout() gefunden")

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

        # Automatisierbarkeit
        if row["automatable"] not in ("ja", "nein"):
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

            # Choice-Reihenfolge: Code vs. Editor
            binding = bindings.get(pid)
            if binding is None:
                findings.append(
                    "%s: Choice-Reihenfolge nicht pruefbar - kein UI-Control "
                    "gebunden" % pid)
            else:
                ctl_var = binding[1]
                if ctl_var in descriptor_items:
                    # Die Liste stammt direkt aus dem Deskriptor (WP-21).
                    if descriptor_items[ctl_var] != pid:
                        findings.append(
                            "%s: Editor-Liste fuer UI-Control '%s' stammt aus "
                            "dem Deskriptor-Parameter '%s' statt '%s'"
                            % (pid, ctl_var, descriptor_items[ctl_var], pid))
                else:
                    ed_choices = editor_items.get(ctl_var)
                    if ed_choices is None:
                        findings.append(
                            "%s: Choice-Reihenfolge nicht pruefbar - fuer UI-Control "
                            "'%s' keine statische addItemList-Reihenfolge gefunden "
                            "(dynamisch aufgebaut?)" % (pid, ctl_var))
                    else:
                        idx = _first_diff(p["choices"], ed_choices)
                        if idx >= 0:
                            findings.append(
                                "%s: Choice-Reihenfolge Code vs. Editor weicht am "
                                "Index %d ab (Code='%s', Editor='%s')"
                                % (pid, idx,
                                   p["choices"][idx] if idx < len(p["choices"]) else "<fehlt>",
                                   ed_choices[idx] if idx < len(ed_choices) else "<fehlt>"))

    # --- UI-Bindung (U1) --------------------------------------------------
    for p in code_params:
        if p["id"] not in bindings:
            findings.append(
                "Parameter '%s': kein UI-Control im Editor gebunden"
                % p["id"])
    for pid in bindings:
        if pid not in code_by_id:
            findings.append(
                "UI-Bindung '%s' ohne zugehoerigen Code-Parameter" % pid)

    # --- Ausgabe ----------------------------------------------------------
    print("PitchLab Parameterabgleich (Code <-> docs/PARAMETERS.md <-> Editor)")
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
