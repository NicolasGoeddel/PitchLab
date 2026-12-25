#!/usr/bin/env python3
"""PitchLab - UI Controls Guide generator (docs/CONTROLS.md).

Sources of truth:
  - Parameter metadata (ID, label, type, range, default, choices) from
    ``src/core/pl_params.c`` (reusing the parser in ``tests/ui_param_coverage.py``).
  - Tab names, tab summaries, and English parameter help text from
    ``hosts/dpf/ui_lab/PitchLabDpfUIHelp.cpp``.
  - Section grouping from the Quick Bar (``drawQuickBar``) and the 8 deck
    tabs (``drawDeck*``) in ``hosts/dpf/ui_lab/PitchLabDpfUI*.cpp``.

Usage:
    python3 scripts/gen_controls_doc.py            # write docs/CONTROLS.md
    python3 scripts/gen_controls_doc.py --check    # verify up-to-date (ctest)

No external dependencies. Deterministic output.
"""

import importlib.util
import os
import re
import sys
import tempfile

# Avoid writing __pycache__ into the source tree.
sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
TESTS = os.path.join(ROOT, "tests")
UI_DIR = os.path.join(ROOT, "hosts", "dpf", "ui_lab")

PARAMS_C = os.path.join(ROOT, "src", "core", "pl_params.c")
PARAMS_H = os.path.join(ROOT, "src", "core", "pl_params.h")
HELP_CPP = os.path.join(UI_DIR, "PitchLabDpfUIHelp.cpp")
DOCS = os.path.join(ROOT, "docs", "CONTROLS.md")

DECK_SPECS = [
    (0, "engine", os.path.join(UI_DIR, "PitchLabDpfUIDeckCore.cpp"),
     "void PitchLabDpfUI::drawDeckEngine("),
    (1, "formant_beatbox", os.path.join(UI_DIR, "PitchLabDpfUIDeckCore.cpp"),
     "void PitchLabDpfUI::drawDeckFormant("),
    (2, "harmony", os.path.join(UI_DIR, "PitchLabDpfUIDeckHarmony.cpp"),
     "void PitchLabDpfUI::drawDeckHarmony("),
    (3, "humanize", os.path.join(UI_DIR, "PitchLabDpfUIDeckHumanize.cpp"),
     "void PitchLabDpfUI::drawDeckHumanize("),
    (4, "voices_mix", os.path.join(UI_DIR, "PitchLabDpfUIDeckCore.cpp"),
     "void PitchLabDpfUI::drawDeckVoices("),
    (5, "midi_expr", os.path.join(UI_DIR, "PitchLabDpfUIDeckCore.cpp"),
     "void PitchLabDpfUI::drawDeckMidi("),
    (6, "detection", os.path.join(UI_DIR, "PitchLabDpfUIDeckDetection.cpp"),
     "void PitchLabDpfUI::drawDeckDetection("),
    (7, "freeze_env", os.path.join(UI_DIR, "PitchLabDpfUIDeckFreeze.cpp"),
     "void PitchLabDpfUI::drawDeckFreeze("),
]

QUICK_BAR_SPEC = (
    "quick_bar",
    os.path.join(UI_DIR, "PitchLabDpfUIChrome.cpp"),
    "void PitchLabDpfUI::drawQuickBar(",
)

DECK_IMAGES = {
    "engine": [
        ("Phase Vocoder", "images/section_engine_vocoder.png",
         "**Phase Vocoder:** STFT controls (`FFT Size`, `Oversampling`, `Phase-Lock`)."),
        ("Multi-Res FFT", "images/section_engine_multires.png",
         "**Multi-Res FFT:** adds `High-Band FFT`, `Auto`, and `Band Split` crossover."),
        ("Pitch-Sync FFT", "images/section_engine_psync.png",
         "**Pitch-Sync FFT:** window-synchronous engine controlled by `Pitch-Sync Window`."),
        ("WSOLA and PSOLA time-domain", "images/section_engine_time_domain.png",
         "**WSOLA / PSOLA:** both time-domain engines share this compact panel layout (no FFT parameters)."),
    ],
    "harmony": [
        ("Harmony deck in Scale mode", "images/section_harmony_scale.png",
         "**Scale mode (SATB Choir):** Key, Scale, scale-note strip, Voicing, Choir Motion, and Avoid Lead."),
        ("Harmony deck with Custom Choir", "images/section_harmony_custom_choir.png",
         "**Scale mode (Custom Choir):** 2×4 register/follow counter grid packing up to 16 voice slots."),
        ("Harmony deck in MIDI Chord mode", "images/section_harmony_midi_chord.png",
         "**MIDI Chord mode:** live chord detection, 12-note chord strip, and `Chord Hold`."),
        ("Harmony deck in Fixed Stack mode", "images/section_harmony_fixed_stack.png",
         "**Fixed Stack mode:** quick presets, `Fill to Max Voices`, and 8 semitone offset rows (`V1`–`V8`)."),
    ],
}

# Parameter groups rendered as a single concise entry in docs/CONTROLS.md while
# still verifying every underlying symbol is bound in the UI.
COLLAPSED_GROUPS = [
    (
        "Stack Slots 1–8",
        "PL_PARAM_STACK_SLOT_1",
        ["PL_PARAM_STACK_SLOT_%d" % i for i in range(1, 9)],
        "`stackSlot1`–`stackSlot8` · -25 to 24 · defaults: `stackSlot1` 0, "
        "`stackSlot2`–`stackSlot8` -25 (Off)",
    ),
    (
        "Custom Choir Slots 1–16",
        "PL_PARAM_HARMONY_SLOT_1",
        ["PL_PARAM_HARMONY_SLOT_%d" % i for i in range(1, 17)],
        "`harmonySlot1`–`harmonySlot16` · choices: Off, Bass, Baritone, "
        "Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th · "
        "defaults: `harmonySlot1` Bass, `harmonySlot2` Tenor, `harmonySlot3` "
        "Alto, `harmonySlot4` Soprano, `harmonySlot5`–`harmonySlot16` Off",
    ),
]

FORMAT_VERSION = 2


def _load_shared_parser():
    path = os.path.join(TESTS, "ui_param_coverage.py")
    spec = importlib.util.spec_from_file_location("pl_ui_param_coverage", path)
    if spec is None or spec.loader is None:
        raise RuntimeError("Could not load shared parser: %s" % path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


cov = _load_shared_parser()


def read_text(path):
    with open(path, "r", encoding="utf-8") as f:
        return f.read()


def write_text(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def _concat_c_strings(expr):
    """Join adjacent C string literals into a single Python string."""
    parts = re.findall(r'"((?:\\.|[^"\\])*)"', expr)
    if not parts:
        return ""
    joined = "".join(parts)
    joined = joined.replace(r"\"", '"').replace(r"\n", " ").replace(r"\\", "\\")
    return re.sub(r"\s+", " ", joined).strip()


def _extract_func_body(text, sig):
    start = text.find(sig)
    if start < 0:
        return None
    brace = text.find("{", start)
    if brace < 0:
        return None
    end = cov.find_matching(text, brace, "{", "}")
    if end < 0:
        return None
    return text[brace + 1:end]


def parse_param_labels(params_text):
    """Return {PL_PARAM_*: display_label} from kParams in pl_params.c."""
    body = cov._extract_array_body(params_text, "kParams")
    out = {}
    if body is None:
        return out
    for enum_sym, entry in cov._iter_designated_entries(body):
        fields = cov.split_top_level(entry)
        if len(fields) >= 2:
            label = _concat_c_strings(fields[1])
            if label:
                out[enum_sym] = label
    return out


def parse_tab_info(help_text):
    """Parse tabName(int) and tabHelpSummary(int) from PitchLabDpfUIHelp.cpp."""
    names = {}
    summaries = {}

    name_body = _extract_func_body(help_text, "const char* tabName(")
    if name_body:
        for case_val, label in re.findall(
                r"case\s+(\d+)\s*:\s*return\s+\"([^\"]+)\"\s*;", name_body):
            names[int(case_val)] = label
        dm = re.search(r"default\s*:\s*return\s+\"([^\"]+)\"\s*;", name_body)
        if dm and 0 not in names:
            names[0] = dm.group(1)

    sum_body = _extract_func_body(help_text, "const char* tabHelpSummary(")
    if sum_body:
        for case_val, s in re.findall(
                r"case\s+(\d+)\s*:\s*return\s+((?:\"[^\"]*\"\s*)+);", sum_body):
            summaries[int(case_val)] = _concat_c_strings(s)
        dm = re.search(
            r"default\s*:\s*return\s+((?:\"[^\"]*\"\s*)+);", sum_body)
        if dm and 7 not in summaries:
            summaries[7] = _concat_c_strings(dm.group(1))

    return names, summaries


def parse_param_help(help_text):
    """Parse paramHelpText(int) -> {PL_PARAM_*: (summary, detail)}."""
    body = _extract_func_body(help_text, "RichHelpText paramHelpText(")
    if not body:
        raise RuntimeError("paramHelpText() not found in %s" % HELP_CPP)
    out = {}
    # Match one or more consecutive `case PL_PARAM_*:` labels before `return {`
    # so fallthrough groups (e.g. HARMONY_SLOT_1..16, STACK_SLOT_1..8) share
    # the same help text.
    pattern = re.compile(
        r"((?:case\s+PL_PARAM_\w+\s*:\s*)+)return\s*\{")
    for m in pattern.finditer(body):
        syms = re.findall(r"case\s+(PL_PARAM_\w+)\s*:", m.group(1))
        open_idx = m.end() - 1
        close_idx = cov.find_matching(body, open_idx, "{", "}")
        if close_idx < 0:
            continue
        inner = body[open_idx + 1:close_idx]
        parts = cov.split_top_level(inner)
        if len(parts) >= 2:
            val = (_concat_c_strings(parts[0]),
                   _concat_c_strings(parts[1]))
            for sym in syms:
                out[sym] = val
    return out


def _collect_bound_params(func_body, valid_syms, slot_count):
    """Extract bound PL_PARAM_* symbols from a draw function in order."""
    hits = []

    def add(pos, sym):
        if sym in valid_syms:
            hits.append((pos, sym))

    # Direct widget helper calls (matching ui_param_coverage patterns).
    for _, pat in cov.DPF_PATTERN_A:
        for m in pat.finditer(func_body):
            add(m.start(), m.group(1))

    # Parameter edits / commits (e.g. Quick Bar knobs/combos).
    for m in re.finditer(
            r"(?:commitParamValue|setParamValue|beginParamEdit|endParamEdit)"
            r"\s*\(\s*(PL_PARAM_\w+)", func_body):
        add(m.start(), m.group(1))

    # Static help dot declarations in Quick Bar (captures Freeze button).
    for m in re.finditer(
            r"labelWithHelp\s*\([^;]*?,\s*(PL_PARAM_\w+)", func_body, re.S):
        add(m.start(), m.group(1))

    # Static parameter ID tables inside the function.
    for m in cov.DPF_TABLE_DEF.finditer(func_body):
        syms = re.findall(r"PL_PARAM_\w+", m.group(2))
        for sym in syms:
            add(m.start(), sym)

    # Indexed loops like PL_PARAM_STACK_SLOT_1 + i.
    count = slot_count or 8
    for m in cov.DPF_INDEX_LOOP.finditer(func_body):
        prefix = m.group(1)
        for i in range(1, count + 1):
            add(m.start() + i, "%s_%d" % (prefix, i))

    # Deduplicate while preserving first appearance order.
    hits.sort(key=lambda x: x[0])
    ordered = []
    seen = set()
    for _, sym in hits:
        if sym not in seen:
            seen.add(sym)
            ordered.append(sym)
    return ordered


def _fmt_num(value, is_int):
    if value is None:
        return "-"
    if is_int:
        return "%d" % int(round(value))
    if abs(value - round(value)) < 1e-12:
        return "%.1f" % value
    return "%.10g" % value


def _fmt_meta(param):
    parts = []
    ptype = param["type"]
    parts.append("`%s`" % param["id"])
    if ptype in ("float", "int"):
        is_int = (ptype == "int")
        parts.append("%s to %s" % (_fmt_num(param["min"], is_int),
                                   _fmt_num(param["max"], is_int)))
        parts.append("default %s" % _fmt_num(param["default"], is_int))
    elif ptype == "bool":
        parts.append("bool")
        parts.append("default %s" % ("on" if param["default"] else "off"))
    elif ptype == "choice":
        choices = param["choices"] or []
        idx = param["default_index"]
        default_name = choices[idx] if (idx is not None and 0 <= idx < len(choices)) else "-"
        parts.append("choices: %s" % ", ".join(choices))
        parts.append("default %s" % default_name)
    return " · ".join(parts)


def generate_doc():
    params_text = read_text(PARAMS_C)
    params_h_text = read_text(PARAMS_H)
    help_text = read_text(HELP_CPP)

    choice_arrays = cov.parse_choice_arrays(params_text)
    params = cov.parse_code_params(params_text, choice_arrays)
    if not params:
        raise RuntimeError("No parameters found in %s" % PARAMS_C)

    labels = parse_param_labels(params_text)
    param_by_sym = {p["enum"]: p for p in params}
    valid_syms = set(param_by_sym.keys())
    slot_count = cov.parse_stack_slot_count(params_h_text)

    tab_names, tab_summaries = parse_tab_info(help_text)
    help_map = parse_param_help(help_text)

    missing_help = sorted(valid_syms - set(help_map.keys()))
    if missing_help:
        raise RuntimeError("Missing paramHelpText entries: %s"
                           % ", ".join(missing_help))

    # Strip comments from UI files once per path.
    stripped_cache = {}

    def get_stripped(path):
        if path not in stripped_cache:
            stripped_cache[path] = cov._strip_comments(read_text(path))
        return stripped_cache[path]

    lines = [
        "# PitchLab — UI Controls Guide",
        "",
        "<!-- Generated by scripts/gen_controls_doc.py (format version %d) "
        "- DO NOT edit by hand. -->" % FORMAT_VERSION,
        "",
        "This guide walks through PitchLab's Quick Bar and all 8 deck tabs.",
        "Parameter metadata comes from `src/core/pl_params.c`, descriptions come",
        "from `hosts/dpf/ui_lab/PitchLabDpfUIHelp.cpp`, and section grouping mirrors the",
        "actual UI layout in `hosts/dpf/ui_lab/PitchLabDpfUI*.cpp`.",
        "",
        "For the header bar, 7-stage signal chain, and visualizers, see "
        "[INTERFACE.md](INTERFACE.md).",
        "For the full automatable contract table (ranges, steps, defaults, and",
        "targets), see [PARAMETERS.md](PARAMETERS.md).",
        "",
        "## Quick Bar",
        "",
        "Always visible at the top of the editor for fast live access.",
        "",
        "![Quick Bar controls](images/section_%s.png)" % QUICK_BAR_SPEC[0],
        "",
    ]

    # Quick Bar section
    qb_body = _extract_func_body(get_stripped(QUICK_BAR_SPEC[1]),
                                 QUICK_BAR_SPEC[2])
    if qb_body is None:
        raise RuntimeError("drawQuickBar() not found in %s" % QUICK_BAR_SPEC[1])
    qb_syms = _collect_bound_params(qb_body, valid_syms, slot_count)
    covered = set(qb_syms)

    for sym in qb_syms:
        p = param_by_sym[sym]
        summary, detail = help_map[sym]
        title = labels.get(sym, p["id"])
        lines.append("- **%s** (%s) — %s" % (title, _fmt_meta(p), summary))
    lines.append("")

    # Deck tab sections
    for tab_idx, slug, path, sig in DECK_SPECS:
        tname = tab_names.get(tab_idx, slug)
        tsum = tab_summaries.get(tab_idx, "")
        body = _extract_func_body(get_stripped(path), sig)
        if body is None:
            raise RuntimeError("Function %s not found in %s" % (sig, path))
        syms = _collect_bound_params(body, valid_syms, slot_count)
        covered.update(syms)

        lines.append("## %s" % tname)
        lines.append("")
        if tsum:
            lines.append("%s" % tsum)
            lines.append("")
        if slug in DECK_IMAGES:
            for alt, img_path, caption in DECK_IMAGES[slug]:
                lines.append("![%s](%s)" % (alt, img_path))
                lines.append("")
                lines.append(caption)
                lines.append("")
        else:
            lines.append("![%s deck tab](images/section_%s.png)" % (tname, slug))
            lines.append("")

        group_by_head = {g[1]: g for g in COLLAPSED_GROUPS}
        grouped_members = set()
        for _, head, members, _ in COLLAPSED_GROUPS:
            grouped_members.update(members)

        for sym in syms:
            if sym in group_by_head:
                g_title, g_head, g_members, g_meta = group_by_head[sym]
                # Only collapse when all group members live in this tab.
                if all(m in syms for m in g_members):
                    summary, detail = help_map[g_head]
                    lines.append("### %s" % g_title)
                    lines.append("")
                    lines.append("_%s_" % g_meta)
                    lines.append("")
                    lines.append("%s %s" % (summary, detail))
                    lines.append("")
                    continue
            elif sym in grouped_members:
                head_sym = next(
                    g[1] for g in COLLAPSED_GROUPS if sym in g[2])
                members = next(
                    g[2] for g in COLLAPSED_GROUPS if sym in g[2])
                if head_sym in syms and all(m in syms for m in members):
                    continue

            p = param_by_sym[sym]
            summary, detail = help_map[sym]
            title = labels.get(sym, p["id"])
            lines.append("### %s" % title)
            lines.append("")
            lines.append("_%s_" % _fmt_meta(p))
            lines.append("")
            lines.append("%s %s" % (summary, detail))
            lines.append("")

    missing_ui = sorted(valid_syms - covered)
    if missing_ui:
        raise RuntimeError(
            "Parameters not assigned to any Quick Bar or deck section: %s"
            % ", ".join(missing_ui))

    return "\n".join(lines).rstrip() + "\n", len(params)


def first_difference_line(a, b):
    al = a.splitlines()
    bl = b.splitlines()
    for i in range(max(len(al), len(bl))):
        left = al[i] if i < len(al) else "<missing>"
        right = bl[i] if i < len(bl) else "<missing>"
        if left != right:
            return i + 1, left, right
    return 0, "", ""


def main(argv):
    check_only = "--check" in argv[1:]
    try:
        new_doc, count = generate_doc()
    except (OSError, RuntimeError) as e:
        print("ERROR: %s" % e)
        return 2

    if not check_only:
        write_text(DOCS, new_doc)
        print("CONTROLS.md updated: %d parameters (format version %d)"
              % (count, FORMAT_VERSION))
        return 0

    tmpdir = tempfile.mkdtemp(prefix="pl_controls_doc_")
    tmp_path = os.path.join(tmpdir, "CONTROLS.md")
    try:
        write_text(tmp_path, new_doc)
        generated = read_text(tmp_path)
        committed = read_text(DOCS)
    except OSError as e:
        print("ERROR: %s" % e)
        return 2

    if generated == committed:
        print("controls_doc_up_to_date: PASS (%d parameters, format version %d)"
              % (count, FORMAT_VERSION))
        return 0

    line_no, exp, got = first_difference_line(committed, generated)
    print("controls_doc_up_to_date: FAIL - docs/CONTROLS.md differs from "
          "sources.")
    if line_no > 0:
        print("  first difference at line %d" % line_no)
        print("  committed : %s" % exp)
        print("  generated : %s" % got)
    print("  Run 'python3 scripts/gen_controls_doc.py' to regenerate.")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
