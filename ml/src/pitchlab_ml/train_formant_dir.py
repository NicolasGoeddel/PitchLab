"""Ein-Befehl-Trainer fuer Formant-Modelle aus einem WAV-Ordner.

Pipeline:
  1. C-Extraktor ``pl_dataset_gen`` (aus ``build-dsgen``) erzeugt die
     Reflexionskoeffizienten-CSV (Ordnung 64) fuer ``--rate``.
  2. ``prepare`` baut den leakfreien Paar-Index (80/20 je Datei).
  3. ``train`` trainiert das MLP (Huellen-Loss in dB) auf der GPU.
  4. Optional: bestes Modell nach ``models/formant/<name>.json`` kopieren und
     ``pitchlab-export-weights`` ausfuehren (dann genuegt ``make buildnn``).

Aufruf::

    cd ml
    uv run pitchlab-train-formant-dir --wav-dir /pfad/zu/wavs --name Nicolas
    uv run pitchlab-train-formant-dir --wav-dir ... --name Nicolas \\
        --epochs 150 --batch-size 4096 --log-file ../tmp/formant.log
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
from pathlib import Path


def _repo_root() -> Path:
    return Path(__file__).resolve().parents[3]


class _Log:
    """stdout + optionale zeilengepufferte Logdatei."""

    def __init__(self, log_file: Path | None):
        self.fp = None
        if log_file is not None:
            log_file.parent.mkdir(parents=True, exist_ok=True)
            self.fp = log_file.open("w", encoding="utf-8", buffering=1)

    def __call__(self, msg: str) -> None:
        print(msg, flush=True)
        if self.fp is not None:
            self.fp.write(msg + "\n")
            self.fp.flush()

    def close(self) -> None:
        if self.fp is not None:
            self.fp.close()


class _Tee:
    def __init__(self, stream, log: _Log):
        self.stream = stream
        self.log = log

    def write(self, data):
        self.stream.write(data)
        if self.log.fp is not None:
            self.log.fp.write(data)
            self.log.fp.flush()
        return len(data)

    def flush(self):
        self.stream.flush()
        if self.log.fp is not None:
            self.log.fp.flush()


def _find_dataset_gen(root: Path, log: _Log) -> Path:
    candidates = [
        root / "build-dsgen" / "pl_dataset_gen",
        root / "build-dg" / "pl_dataset_gen",
        root / "build" / "pl_dataset_gen",
    ]
    for c in candidates:
        if c.is_file():
            return c
    build_dir = root / "build-dsgen"
    log(f"[formant-dir] pl_dataset_gen fehlt; baue in {build_dir} ...")
    subprocess.run(
        ["cmake", "-S", str(root), "-B", str(build_dir),
         "-DCMAKE_BUILD_TYPE=Release", "-DPL_WITH_JUCE=OFF",
         "-DPL_BUILD_DATASET_GEN=ON"],
        check=True,
    )
    subprocess.run(
        ["cmake", "--build", str(build_dir), "--target", "pl_dataset_gen",
         "--parallel"],
        check=True,
    )
    exe = build_dir / "pl_dataset_gen"
    if not exe.is_file():
        raise SystemExit(f"pl_dataset_gen nicht gebaut: {exe}")
    return exe


def _run(cmd: list[str], log: _Log) -> int:
    log("[formant-dir] $ " + " ".join(cmd))
    with subprocess.Popen(cmd, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True,
                          bufsize=1) as proc:
        assert proc.stdout is not None
        for line in proc.stdout:
            log(line.rstrip("\n"))
    rc = proc.returncode
    if rc != 0:
        raise SystemExit(f"Schritt fehlgeschlagen (rc={rc}): {cmd[0]}")
    return rc


def build_parser() -> argparse.ArgumentParser:
    root = _repo_root()
    p = argparse.ArgumentParser(
        prog="pitchlab-train-formant-dir",
        description=("Trainiert ein Formant-MLP aus einem WAV-Ordner und "
                     "exportiert es nach models/formant/<name>.json."),
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--wav-dir", type=Path, required=True,
                   help="Ordner mit sauberen Gesangs-WAVs (rekursiv)")
    p.add_argument("--name", type=str, required=True,
                   help="Modellname (Ziel models/formant/<name>.json)")
    p.add_argument("--epochs", type=int, default=150)
    p.add_argument("--batch-size", type=int, default=0,
                   help="0 = grosser GPU-Batch (4096)")
    p.add_argument("--rate", type=int, default=48000)
    p.add_argument("--log-file", type=Path, default=None,
                   help="optional: zusaetzlich in diese Datei schreiben")
    p.add_argument("--export", action=argparse.BooleanOptionalAction,
                   default=True,
                   help="Modell kopieren und pitchlab-export-weights ausfuehren")
    p.add_argument("--work-dir", type=Path, default=root / "build-dg",
                   help="Arbeitsverzeichnis (CSV/Paare/Checkpoints)")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if not args.wav_dir.is_dir():
        print(f"Fehler: --wav-dir nicht gefunden: {args.wav_dir}",
              file=sys.stderr)
        return 2

    root = _repo_root()
    work = args.work_dir / f"custom_{args.name}"
    pairs_dir = work / "pairs"
    model_dir = work / "models"
    work.mkdir(parents=True, exist_ok=True)
    pairs_dir.mkdir(parents=True, exist_ok=True)
    model_dir.mkdir(parents=True, exist_ok=True)

    log = _Log(args.log_file)
    old_stdout = sys.stdout
    sys.stdout = _Tee(old_stdout, log)
    try:
        gen = _find_dataset_gen(root, log)
        csv_path = work / f"dataset_{args.rate}.csv"
        _run([str(gen), "--dir", str(args.wav_dir), "--recursive",
              "--require-sr", str(args.rate), "--out", str(csv_path),
              "--coefficients", "64", "--overwrite"], log)

        from pitchlab_ml.prepare import build_parser as prepare_parser
        from pitchlab_ml.prepare import prepare_rate

        pargs = prepare_parser().parse_args([
            "--rate", str(args.rate),
            "--datasets-dir", str(work),
            "--out-dir", str(pairs_dir),
            "--max-pairs-per-file", "0",
            "--val-singer-fraction", "0.20",
            "--overwrite",
        ])
        prepare_rate(args.rate, pargs)

        batch = args.batch_size if args.batch_size > 0 else 4096
        from pitchlab_ml.train import build_parser as train_parser
        from pitchlab_ml.train import main as train_main

        targv = [
            "--rate", str(args.rate),
            "--pairs-dir", str(pairs_dir),
            "--out-dir", str(model_dir),
            "--epochs", str(args.epochs),
            "--batch-size", str(batch),
            "--hidden-sizes", "64,128,64",
            "--device", "auto",
        ]
        rc = train_main(targv)
        if rc != 0:
            log(f"[formant-dir] Training meldet rc={rc}")
            return rc

        src_model = model_dir / f"formant_model_{args.rate}.json"
        if not src_model.is_file():
            log(f"[formant-dir] Modell fehlt: {src_model}")
            return 1

        if args.export:
            dst_dir = root / "models" / "formant"
            dst_dir.mkdir(parents=True, exist_ok=True)
            dst = dst_dir / f"{args.name}.json"
            shutil.copyfile(src_model, dst)
            log(f"[formant-dir] Modell kopiert: {dst}")
            from pitchlab_ml.export_weights import main as export_main
            export_main([])
        else:
            log("[formant-dir] --no-export: models/formant/ unveraendert")
        return 0
    finally:
        sys.stdout = old_stdout
        log.close()


if __name__ == "__main__":
    raise SystemExit(main())
