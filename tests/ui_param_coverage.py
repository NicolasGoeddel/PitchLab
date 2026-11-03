#!/usr/bin/env python3
"""PitchLab U1 - UI-Parameterabgleich.

Prueft, dass jeder in createParameterLayout() registrierte Parameter auch im
Editor an ein Control gebunden ist (ueber AudioProcessorValueTreeState-
Attachment). Gibt die Zuordnung "Parameter -> Control-Typ" aus und beendet
sich mit Exit-Code 1, wenn ein Parameter in der UI fehlt.
"""

import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, "..", "src"))

PROCESSOR = os.path.join(SRC, "PluginProcessor.cpp")
EDITOR = os.path.join(SRC, "gui", "PluginEditor.cpp")


def read(path):
    with open(path, "r", encoding="utf-8") as f:
        return f.read()


def registered_params(text):
    # juce::ParameterID{ "id", 1 }
    return re.findall(r'juce::ParameterID\s*\{\s*"([^"]+)"', text)


def editor_bindings(text):
    # std::make_unique<SliderAttachment>(processorRef.parameters, "id", ctl)
    # bzw. ComboAttachment / ButtonAttachment.
    pat = re.compile(
        r'std::make_unique<\s*(\w+)\s*>\s*\(\s*processorRef\.parameters\s*,\s*"([^"]+)"'
    )
    out = {}
    for ctl_type, pid in pat.findall(text):
        out[pid] = ctl_type
    return out


def main():
    try:
        proc_text = read(PROCESSOR)
        ed_text = read(EDITOR)
    except OSError as e:
        print("FEHLER: %s" % e)
        return 2

    params = registered_params(proc_text)
    # Duplikate entfernen, Reihenfolge bewahren.
    seen = []
    for p in params:
        if p not in seen:
            seen.append(p)

    bindings = editor_bindings(ed_text)

    print("Registrierte Parameter : %d" % len(seen))
    print("UI-Bindungen (Editor)  : %d" % len(bindings))
    print("")
    print("%-22s | %-18s | %s" % ("Parameter", "UI-Control", "Status"))
    print("-" * 60)

    missing = []
    for pid in seen:
        ctl = bindings.get(pid)
        if ctl is None:
            missing.append(pid)
            print("%-22s | %-18s | FEHLT" % (pid, "-"))
        else:
            print("%-22s | %-18s | ok" % (pid, ctl))

    # Bindungen ohne zugehoerigen Parameter (Tippfehler o. ae.).
    extra = [pid for pid in bindings if pid not in seen]
    if extra:
        print("")
        print("WARNUNG: UI-Bindungen ohne Parameter: %s" % ", ".join(extra))

    print("")
    if missing:
        print("ERGEBNIS: FAIL - %d Parameter ohne UI-Control: %s"
              % (len(missing), ", ".join(missing)))
        return 1

    print("ERGEBNIS: PASS - alle %d Parameter sind in der UI gebunden." % len(seen))
    return 0 if not extra else 1


if __name__ == "__main__":
    sys.exit(main())
