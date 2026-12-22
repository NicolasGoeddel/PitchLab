#!/usr/bin/env python3
"""PitchLab version helper (single source of truth: repo-root VERSION).

Usage:
    python3 scripts/bump_version.py --show          # print current version
    python3 scripts/bump_version.py --check         # validate VERSION file
    python3 scripts/bump_version.py <MAJOR.MINOR.PATCH>  # update VERSION

Version constraints:
  - Strict SemVer: MAJOR.MINOR.PATCH (non-negative integers, no leading 'v').
  - DPF packs plugin versions into d_version(uint8_t, uint8_t, uint8_t), so
    each component must be in 0..255.
"""

import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
VERSION_FILE = os.path.join(ROOT, "VERSION")

SEMVER_RE = re.compile(r"^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)$")


def parse_version(raw: str) -> tuple[int, int, int]:
    text = raw.strip()
    m = SEMVER_RE.match(text)
    if not m:
        raise ValueError(
            f"Invalid SemVer '{text}': expected MAJOR.MINOR.PATCH (e.g. 1.0.0)"
        )
    parts = tuple(int(g) for g in m.groups())
    for name, val in zip(("major", "minor", "patch"), parts):
        if not (0 <= val <= 255):
            raise ValueError(
                f"Version {name}={val} out of range 0..255 "
                "(DPF d_version() uses uint8_t per component)"
            )
    return parts  # type: ignore[return-value]


def read_current() -> str:
    with open(VERSION_FILE, "r", encoding="utf-8") as f:
        return f.read().strip()


def main(argv: list[str]) -> int:
    if len(argv) != 2 or argv[1] in ("-h", "--help"):
        print(__doc__.strip())
        return 0 if (len(argv) == 2 and argv[1] in ("-h", "--help")) else 2

    arg = argv[1]

    if arg == "--show":
        try:
            cur = read_current()
            parse_version(cur)
        except (OSError, ValueError) as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return 1
        print(cur)
        return 0

    if arg == "--check":
        try:
            cur = read_current()
            parse_version(cur)
        except (OSError, ValueError) as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return 1
        print(f"VERSION OK: {cur}")
        return 0

    try:
        new_ver = arg.lstrip("v") if arg.startswith("v") else arg
        if arg.startswith("v"):
            raise ValueError(
                f"Do not prefix with 'v' (pass '{new_ver}', not '{arg}')"
            )
        parse_version(new_ver)
        old_ver = read_current() if os.path.exists(VERSION_FILE) else "<none>"
        with open(VERSION_FILE, "w", encoding="utf-8", newline="\n") as f:
            f.write(new_ver + "\n")
    except (OSError, ValueError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    print(f"Updated VERSION: {old_ver} -> {new_ver}")
    print("CMake, CLAP, LV2, VST3, Standalone, and the UI header read VERSION automatically.")
    print("")
    print("Next steps:")
    print(f"  1. Update CHANGELOG.md (see docs/RELEASE_TEMPLATE.md, git log v{old_ver}..HEAD)")
    print("  2. Rebuild & run tests: make && make test && make test-dpf")
    print(f"  3. Commit VERSION + CHANGELOG.md and tag: git tag -a v{new_ver} -m \"PitchLab v{new_ver}\"")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
