"""Exportiert alle Beatbox-/Gesangs-Trennmodelle als C-Header.

Liest alle ``*.json`` aus ``models/beatbox/`` (Default) und schreibt
``src/dsp/pl_beatbox_weights.h``. Modellnamen stehen in beiden Builds bereit,
die Float-Arrays und die Registry ``PL_BBNN_MODELS`` nur bei
``PL_ENABLE_FORMANT_NN``. Anzeigename = Dateistamm mit ``_`` -> Leerzeichen,
``Default`` zuerst, sonst alphabetisch.

Usage::

    uv run pitchlab-export-beatbox
    uv run pitchlab-export-beatbox --input build-dg/models/beatbox_sep_48000.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import struct
import sys
from pathlib import Path

from pitchlab_ml.beatbox_features import HIDDEN_SIZE, HOP_SIZE, N_BANDS, N_FEATS, N_FFT


def _repo_root() -> Path:
    return Path(__file__).resolve().parents[3]


def display_name(stem: str) -> str:
    return stem.replace("_", " ")


def _model_sort_key(path: Path):
    stem = path.stem
    return (0 if stem.lower() == "default" else 1, stem.lower(), stem)


def collect_models(models_dir: Path, single: Path | None) -> list[Path]:
    if single is not None:
        if not single.is_file():
            raise SystemExit(f"Error: model not found: {single}")
        return [single]
    if not models_dir.is_dir():
        raise SystemExit(f"Error: model directory not found: {models_dir}")
    files = sorted(models_dir.glob("*.json"), key=_model_sort_key)
    if not files:
        raise SystemExit(f"Error: no *.json in {models_dir}")
    return files


def _c_float(v: float) -> str:
    if not math.isfinite(v):
        raise SystemExit(f"Non-finite value in beatbox model: {v!r}")
    s = f"{v:.9g}"
    if "." not in s and "e" not in s and "E" not in s:
        s += ".0"
    return s + "f"


def _fmt(values: list[float], per_line: int = 8) -> str:
    parts = [_c_float(v) for v in values]
    lines = []
    for start in range(0, len(parts), per_line):
        lines.append("    " + ", ".join(parts[start:start + per_line]) + ",")
    return "\n".join(lines)


def _sha256(arrays: list[list[float]]) -> str:
    h = hashlib.sha256()
    for arr in arrays:
        for v in arr:
            h.update(struct.pack("<f", struct.unpack("<f", struct.pack("<f", v))[0]))
    return h.hexdigest()


def _check_model(model: dict, path: Path) -> None:
    errs: list[str] = []
    if model.get("format") != "pitchlab-beatbox-gru":
        errs.append(f"unexpected format: {model.get('format')!r}")
    if model.get("n_fft") != N_FFT:
        errs.append(f"n_fft {model.get('n_fft')} != {N_FFT}")
    if model.get("hop_size") != HOP_SIZE:
        errs.append(f"hop_size {model.get('hop_size')} != {HOP_SIZE}")
    if model.get("n_bands") != N_BANDS:
        errs.append(f"n_bands {model.get('n_bands')} != {N_BANDS}")
    if model.get("in_dim") != N_FEATS:
        errs.append(f"in_dim {model.get('in_dim')} != {N_FEATS}")
    if model.get("hidden_size") != HIDDEN_SIZE:
        errs.append(f"hidden_size {model.get('hidden_size')} != {HIDDEN_SIZE}")

    expected_shapes = {
        "input_mean": N_FEATS,
        "input_std": N_FEATS,
        "fc_in_w": HIDDEN_SIZE * N_FEATS,
        "fc_in_b": HIDDEN_SIZE,
        "gru1_w_ih": 3 * HIDDEN_SIZE * HIDDEN_SIZE,
        "gru1_b_ih": 3 * HIDDEN_SIZE,
        "gru1_w_hh": 3 * HIDDEN_SIZE * HIDDEN_SIZE,
        "gru1_b_hh": 3 * HIDDEN_SIZE,
        "gru2_w_ih": 3 * HIDDEN_SIZE * HIDDEN_SIZE,
        "gru2_b_ih": 3 * HIDDEN_SIZE,
        "gru2_w_hh": 3 * HIDDEN_SIZE * HIDDEN_SIZE,
        "gru2_b_hh": 3 * HIDDEN_SIZE,
        "fc_out_w": N_BANDS * HIDDEN_SIZE,
        "fc_out_b": N_BANDS,
    }
    weights = model.get("weights", {})
    for k, exp_len in expected_shapes.items():
        src = model if k in ("input_mean", "input_std") else weights
        arr = src.get(k)
        if not isinstance(arr, list) or len(arr) != exp_len:
            got = len(arr) if isinstance(arr, list) else type(arr).__name__
            errs.append(f"{k}: length {got} != {exp_len}")
    if errs:
        raise SystemExit(
            f"{path.name}: beatbox model validation failed:\n  - "
            + "\n  - ".join(errs)
        )


WEIGHT_KEYS = [
    ("input_mean", True),
    ("input_std", True),
    ("fc_in_w", False),
    ("fc_in_b", False),
    ("gru1_w_ih", False),
    ("gru1_b_ih", False),
    ("gru1_w_hh", False),
    ("gru1_b_hh", False),
    ("gru2_w_ih", False),
    ("gru2_b_ih", False),
    ("gru2_w_hh", False),
    ("gru2_b_hh", False),
    ("fc_out_w", False),
    ("fc_out_b", False),
]


def export(models_dir: Path, out_path: Path, single: Path | None = None) -> Path:
    paths = collect_models(models_dir, single)
    models: list[tuple[Path, dict]] = []
    for path in paths:
        model = json.loads(path.read_text(encoding="utf-8"))
        _check_model(model, path)
        models.append((path, model))

    lines: list[str] = []
    lines.append("/*")
    lines.append(" * PitchLab - Multi-Modell-Registry Beatbox/Vocal-Separation (GENERATED).")
    lines.append(" *")
    lines.append(" * Generated by ml/src/pitchlab_ml/beatbox_export.py from:")
    for path, _ in models:
        lines.append(f" *   {path.name}")
    lines.append(" * DO NOT EDIT - re-generate via pitchlab-export-beatbox.")
    lines.append(" * Names in every build; weights/registry only with PL_ENABLE_FORMANT_NN.")
    lines.append(" */")
    lines.append("")
    lines.append("#ifndef PL_BEATBOX_WEIGHTS_H_INCLUDED")
    lines.append("#define PL_BEATBOX_WEIGHTS_H_INCLUDED")
    lines.append("")
    lines.append(f"#define PL_BBNN_MODEL_COUNT ( {len(models)} )")
    for idx, (path, _) in enumerate(models):
        lines.append(f'#define PL_BBNN_NAME_{idx} "{display_name(path.stem)}"')
    names = ", ".join(f"PL_BBNN_NAME_{i}" for i in range(len(models)))
    lines.append("static const char* const "
                 "PL_BBNN_MODEL_NAMES[PL_BBNN_MODEL_COUNT] = {")
    lines.append("    " + names + ",")
    lines.append("};")
    lines.append("")
    lines.append("#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN")
    lines.append("")

    first = models[0][1]
    flat_lists = [
        [float(v) for v in (first[k] if top else first["weights"][k])]
        for k, top in WEIGHT_KEYS
    ]
    digest = _sha256(flat_lists)
    n_params = sum(len(arr) for arr in flat_lists[2:])
    lines.append(f"#define PL_BB_RATE         ( {int(first.get('sample_rate', 48000))} )")
    lines.append(f"#define PL_BB_N_FFT        ( {N_FFT} )")
    lines.append(f"#define PL_BB_HOP          ( {HOP_SIZE} )")
    lines.append(f"#define PL_BB_BANDS        ( {N_BANDS} )")
    lines.append(f"#define PL_BB_FEATS        ( {N_FEATS} )")
    lines.append(f"#define PL_BB_HIDDEN       ( {HIDDEN_SIZE} )")
    lines.append(f"#define PL_BB_PARAM_COUNT  ( {n_params} )")
    lines.append(f'#define PL_BB_SHA256       "{digest}"')
    lines.append("")
    lines.append("typedef struct PL_BeatboxModelWeights {")
    lines.append("    const char*  name;")
    lines.append("    int          fftSize;")
    lines.append("    int          hopSize;")
    lines.append("    int          nBands;")
    lines.append("    int          hiddenSize;")
    lines.append("    const float* inputMean;")
    lines.append("    const float* inputStd;")
    lines.append("    const float* fcInW;")
    lines.append("    const float* fcInB;")
    lines.append("    const float* gru1WIh;")
    lines.append("    const float* gru1BIh;")
    lines.append("    const float* gru1WHh;")
    lines.append("    const float* gru1BHh;")
    lines.append("    const float* gru2WIh;")
    lines.append("    const float* gru2BIh;")
    lines.append("    const float* gru2WHh;")
    lines.append("    const float* gru2BHh;")
    lines.append("    const float* fcOutW;")
    lines.append("    const float* fcOutB;")
    lines.append("} PL_BeatboxModelWeights;")
    lines.append("")

    for idx, (path, model) in enumerate(models):
        lines.append(f"/* Model {idx}: {display_name(path.stem)} ({path.name}) */")
        for key, top in WEIGHT_KEYS:
            arr = model[key] if top else model["weights"][key]
            vals = [float(v) for v in arr]
            lines.append(
                f"static const float pl_bb_m{idx}_{key}[{len(vals)}] = {{"
            )
            lines.append(_fmt(vals, per_line=6))
            lines.append("};")
        lines.append("")

    def ref(idx: int, key: str) -> str:
        return f"pl_bb_m{idx}_{key}"

    lines.append("static const PL_BeatboxModelWeights "
                 "PL_BBNN_MODELS[PL_BBNN_MODEL_COUNT] = {")
    for idx in range(len(models)):
        lines.append(
            "    { PL_BBNN_NAME_%d, %d, %d, %d, %d, %s, %s, %s, %s, %s, %s, "
            "%s, %s, %s, %s, %s, %s, %s, %s },"
            % (
                idx, N_FFT, HOP_SIZE, N_BANDS, HIDDEN_SIZE,
                ref(idx, "input_mean"), ref(idx, "input_std"),
                ref(idx, "fc_in_w"), ref(idx, "fc_in_b"),
                ref(idx, "gru1_w_ih"), ref(idx, "gru1_b_ih"),
                ref(idx, "gru1_w_hh"), ref(idx, "gru1_b_hh"),
                ref(idx, "gru2_w_ih"), ref(idx, "gru2_b_ih"),
                ref(idx, "gru2_w_hh"), ref(idx, "gru2_b_hh"),
                ref(idx, "fc_out_w"), ref(idx, "fc_out_b"),
            )
        )
    lines.append("};")
    lines.append("")
    lines.append("#endif /* PL_ENABLE_FORMANT_NN */")
    lines.append("")
    lines.append("#endif /* PL_BEATBOX_WEIGHTS_H_INCLUDED */")
    lines.append("")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines), encoding="utf-8")
    return out_path


def build_parser() -> argparse.ArgumentParser:
    root = _repo_root()
    p = argparse.ArgumentParser(
        prog="pitchlab-export-beatbox",
        description="Export all Beatbox GRU models to src/dsp/pl_beatbox_weights.h.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--models-dir", type=Path,
                   default=root / "models" / "beatbox",
                   help="Directory with *.json (one model per file)")
    p.add_argument("--input", type=Path, default=None,
                   help="Optional: export only this single model JSON")
    p.add_argument("--out", type=Path,
                   default=root / "src" / "dsp" / "pl_beatbox_weights.h",
                   help="Target C11 header path")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        path = export(args.models_dir, args.out, args.input)
    except SystemExit as exc:
        print(str(exc), file=sys.stderr)
        return 2
    print(f"wrote: {path} ({path.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
