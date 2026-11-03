#!/usr/bin/env python3
"""Ergänzt in der vom JUCE-LV2-Wrapper generierten dsp.ttl die passenden
`units:unit`-Angaben:

  - `plug:pitchSemitones` -> `units:semitone12TET`
  - `plug:carrierLevel`   -> `units:decibel`

Der JUCE-LV2-Wrapper (8.0.12) schreibt für Parameterobjekte keine
`units:unit`-Angabe. Damit Pitch als Halbton-Wert (-24 … +24) und der
Carrier-Level als dB-Wert (-60 … +12) erkennbar sind, werden diese Zeilen
idempotent nach `rdfs:range` eingefügt. Aufruf:
    patch_lv2_units.py <pfad/zu/dsp.ttl>
"""

import sys
import pathlib

# (Parameter-URI, einzufuegende units:unit-Zeile, Marker zur Idempotenz)
TARGETS = [
    ("plug:pitchSemitones", "\tunits:unit units:semitone12TET ;\n",
     "units:unit units:semitone12TET"),
    ("plug:carrierLevel", "\tunits:unit units:decibel ;\n",
     "units:unit units:decibel"),
]


def add_unit(lines, param: str, unit_line: str, marker: str) -> bool:
    """Fuegt die Unit-Zeile fuer einen Parameter ein. Rueckgabe: True (ok)."""
    for i, line in enumerate(lines):
        if line.startswith(param):
            window_end = min(i + 16, len(lines))
            if any(marker in lines[k] for k in range(i, window_end)):
                return True  # bereits vorhanden (idempotent)
            for j in range(i, window_end):
                if "rdfs:range atom:Float ;" in lines[j]:
                    lines.insert(j + 1, unit_line)
                    return True
            print(f"WARNUNG: rdfs:range für {param} nicht gefunden",
                  file=sys.stderr)
            return False
    return True  # Parameter nicht vorhanden -> kein Fehler (aeltere Builds)


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: patch_lv2_units.py <dsp.ttl>", file=sys.stderr)
        return 2

    path = pathlib.Path(sys.argv[1])
    if not path.is_file():
        print(f"FEHLER: {path} nicht gefunden", file=sys.stderr)
        return 1

    lines = path.read_text(encoding="utf-8").splitlines(keepends=True)

    ok = True
    for param, unit_line, marker in TARGETS:
        if not add_unit(lines, param, unit_line, marker):
            ok = False

    path.write_text("".join(lines), encoding="utf-8")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
