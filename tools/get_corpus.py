#!/usr/bin/env python3
"""
get_corpus.py - WP-75: Testmaterial fuer den Dataset-Generator besorgen.

Laedt VCTK (48 kHz) oder LibriTTS-R (24 kHz), entpackt, prueft die
Samplerate AM MATERIAL und schreibt eine korpus.txt, die pl_dataset_gen
ueber --list direkt lesen kann (eine WAV-Pfad je Zeile).

WICHTIG
  - Das Zielverzeichnis liegt standardmaessig AUSSERHALB des Repos
    (../pitchlab-corpus). Nichts davon darf ins Repo. Innerhalb des Repos
    wird nur gewarnt, wenn das Ziel nicht unter tmp/ liegt.
  - Dieses Skript ist reproduzierbare Infrastruktur und wird getrackt; die
    Daten nicht.
  - Samplerate: pl_dataset_gen erwartet 48 kHz. VCTK ist 48 kHz; LibriTTS-R
    ist 24 kHz und wird von pl_dataset_gen deshalb ABGELEHNT (SR_MISMATCH).
    Das Skript meldet die gemessene Rate ehrlich und bricht bei != 48 kHz
    fuer die Verwendung mit --list nicht ab, sondern warnt mit Hinweis auf
    Resampling.

Aufruf:
  python3 tools/get_corpus.py --source vctk --out ../pitchlab-corpus
  python3 tools/get_corpus.py --source libritts --out ../pitchlab-corpus --parts dev-clean test-clean
  python3 tools/get_corpus.py --source vctk --out ../pitchlab-corpus --max-files 50 --check-only
"""
import argparse
import os
import sys
import tarfile
import urllib.request
import wave
import zipfile

VCTK_URL = "https://datashare.ed.ac.uk/bitstream/handle/10283/3443/VCTK-Corpus-0.92.zip"
LIBRITTS_BASE = "https://www.openslr.org/resources/141/"
LIBRITTS_PARTS = {
    "dev-clean": "dev-clean.tar.gz",
    "test-clean": "test-clean.tar.gz",
    "train-clean-100": "train-clean-100.tar.gz",
}

REPO_MARKER = os.path.basename(os.path.dirname(os.path.abspath(__file__)))


def in_repo(path):
    here = os.path.dirname(os.path.abspath(__file__))
    repo = os.path.dirname(here)
    try:
        return os.path.commonpath([os.path.abspath(path), repo]) == repo
    except ValueError:
        return False


def download(url, dest):
    if os.path.exists(dest):
        sys.stderr.write("  vorhanden, ueberspringe: %s\n" % dest)
        return
    sys.stderr.write("  lade %s -> %s\n" % (url, dest))
    tmp = dest + ".part"
    with urllib.request.urlopen(url) as r, open(tmp, "wb") as f:
        total = int(r.headers.get("Content-Length", "0") or "0")
        got = 0
        while True:
            chunk = r.read(1 << 20)
            if not chunk:
                break
            f.write(chunk)
            got += len(chunk)
            if total:
                sys.stderr.write("\r    %.1f%%" % (100.0 * got / total))
    sys.stderr.write("\n")
    os.replace(tmp, dest)


def extract(archive, outdir):
    sys.stderr.write("  entpacke %s -> %s\n" % (archive, outdir))
    os.makedirs(outdir, exist_ok=True)
    if archive.endswith(".zip"):
        with zipfile.ZipFile(archive) as z:
            z.extractall(outdir)
    elif archive.endswith((".tar.gz", ".tgz")):
        with tarfile.open(archive, "r:gz") as t:
            t.extractall(outdir)
    else:
        raise SystemExit("Unbekanntes Archivformat: %s" % archive)


def probe_rate(path):
    try:
        with wave.open(path, "rb") as w:
            return w.getframerate(), w.getnchannels()
    except Exception:
        return None, None


def collect_wavs(root):
    out = []
    for dirpath, _dirnames, filenames in os.walk(root):
        for fn in filenames:
            if fn.lower().endswith(".wav"):
                out.append(os.path.join(dirpath, fn))
    out.sort()
    return out


def main():
    ap = argparse.ArgumentParser(description="VCTK/LibriTTS-R beschaffen und pruefen")
    ap.add_argument("--source", choices=["vctk", "libritts"], default="vctk")
    ap.add_argument("--out", default=os.path.join("..", "pitchlab-corpus"),
                    help="Zielverzeichnis (Default ausserhalb des Repos)")
    ap.add_argument("--parts", nargs="*", default=["dev-clean", "test-clean"],
                    help="LibriTTS-R-Teile (Default: dev-clean test-clean)")
    ap.add_argument("--max-files", type=int, default=0,
                    help="Nur die ersten N WAVs in korpus.txt (0 = alle)")
    ap.add_argument("--keep-archives", action="store_true",
                    help="Archive nach dem Entpacken nicht loeschen")
    ap.add_argument("--check-only", action="store_true",
                    help="Nur bestehendes Material pruefen, nichts laden")
    args = ap.parse_args()

    outdir = os.path.abspath(args.out)
    if in_repo(outdir) and os.path.commonpath([outdir, os.path.join(
            os.path.dirname(os.path.abspath(__file__)), "..", "tmp")]) != os.path.join(
            os.path.dirname(os.path.abspath(__file__)), "..", "tmp"):
        sys.stderr.write(
            "WARNUNG: Ziel liegt im Repo (%s). Bitte ../pitchlab-corpus oder "
            "tmp/ verwenden - nichts davon committen.\n" % outdir)
    os.makedirs(outdir, exist_ok=True)
    arch_dir = os.path.join(outdir, "_archives")
    os.makedirs(arch_dir, exist_ok=True)

    if not args.check_only:
        if args.source == "vctk":
            arch = os.path.join(arch_dir, os.path.basename(VCTK_URL))
            download(VCTK_URL, arch)
            extract(arch, os.path.join(outdir, "vctk"))
            if not args.keep_archives:
                pass
        else:
            for part in args.parts:
                if part not in LIBRITTS_PARTS:
                    raise SystemExit("Unbekannter LibriTTS-R-Teil: %s" % part)
                fn = LIBRITTS_PARTS[part]
                arch = os.path.join(arch_dir, fn)
                download(LIBRITTS_BASE + fn, arch)
                extract(arch, os.path.join(outdir, "libritts"))

    wavs = collect_wavs(outdir)
    if args.max_files > 0:
        wavs = wavs[: args.max_files]
    if not wavs:
        raise SystemExit("Keine WAV-Dateien unter %s gefunden." % outdir)

    rates = {}
    paths = []
    bad = 0
    for p in wavs:
        rate, ch = probe_rate(p)
        rates[rate] = rates.get(rate, 0) + 1
        if rate is None:
            bad += 1
            continue
        paths.append(p)

    sys.stderr.write("\nSamplerate-Verteilung (am Material gemessen):\n")
    for rate, cnt in sorted(rates.items(), key=lambda kv: (kv[0] is None, kv[0])):
        sys.stderr.write("  %s Hz: %d Datei(en)\n" % (rate, cnt))
    if bad:
        sys.stderr.write("  nicht lesbar: %d\n" % bad)

    if 48000 not in rates:
        sys.stderr.write(
            "WARNUNG: keine 48-kHz-Dateien gefunden. pl_dataset_gen erwartet "
            "48 kHz; anders getaktetes Material wird mit SR_MISMATCH "
            "abgewiesen. Vor der Verwendung auf 48 kHz resampeln.\n")

    korpus = os.path.join(outdir, "korpus.txt")
    with open(korpus, "w", encoding="utf-8") as f:
        f.write("# von tools/get_corpus.py erzeugt (%s)\n" % args.source)
        for p in paths:
            f.write(p + "\n")
    sys.stderr.write("korpus.txt geschrieben: %s (%d Pfade)\n" % (korpus, len(paths)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
