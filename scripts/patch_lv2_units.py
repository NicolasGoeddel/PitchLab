#!/usr/bin/env python3
"""Ergänzt in der vom JUCE-LV2-Wrapper generierten dsp.ttl die Einheit
`units:unit units:semitone12TET` für den Parameter `plug:pitchSemitones`.

Der JUCE-LV2-Wrapper (8.0.12) schreibt für Parameterobjekte keine
`units:unit`-Angabe. Damit der Pitch-Parameter als Halbton-Wert
(-24 … +24) erkennbar ist, wird diese Zeile idempotent nach `rdfs:range`
eingefügt. Aufruf:
    patch_lv2_units.py <pfad/zu/dsp.ttl>
"""

import sys
import pathlib

PARAM = "plug:pitchSemitones"
UNIT_LINE = "\tunits:unit units:semitone12TET ;\n"


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: patch_lv2_units.py <dsp.ttl>", file=sys.stderr)
        return 2

    path = pathlib.Path(sys.argv[1])
    if not path.is_file():
        print(f"FEHLER: {path} nicht gefunden", file=sys.stderr)
        return 1

    lines = path.read_text(encoding="utf-8").splitlines(keepends=True)

    for i, line in enumerate(lines):
        if line.startswith(PARAM):
            window_end = min(i + 16, len(lines))
            if any("units:unit units:semitone12TET" in lines[k]
                   for k in range(i, window_end)):
                return 0  # bereits vorhanden (idempotent)
            for j in range(i, window_end):
                if "rdfs:range atom:Float ;" in lines[j]:
                    lines.insert(j + 1, UNIT_LINE)
                    path.write_text("".join(lines), encoding="utf-8")
                    return 0
            print(f"WARNUNG: rdfs:range für {PARAM} nicht gefunden", file=sys.stderr)
            return 1

    print(f"WARNUNG: {PARAM} nicht in dsp.ttl gefunden", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
