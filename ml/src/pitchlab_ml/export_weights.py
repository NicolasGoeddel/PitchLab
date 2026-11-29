"""Exportiert ein oder mehrere trainierte Formant-Modelle als C-Header.

Liest alle ``*.json`` aus ``models/formant/`` (Default) und schreibt daraus
``src/dsp/pl_formant_weights.h``. Der Header enthaelt:

- in JEDEM Build (NN=0 und NN=1) die Modellnamen (``PL_FNN_MODEL_NAMES`` und
  die Makros ``PL_FNN_NAME_<i>``), damit Parameter-Deskriptor und UI in beiden
  Builds identische Choice-Listen zeigen;
- nur bei ``PL_ENABLE_FORMANT_NN`` die schweren Float-Arrays und die
  Registry ``PL_FNN_MODELS`` (Zeiger, kein Laufzeit-IO).

Der Anzeigename kommt ausschliesslich aus dem Dateinamen: ``_`` wird zu
Leerzeichen, ``Default`` steht zuerst, danach alphabetisch (case-insensitiv).

Aufruf::

    uv run pitchlab-export-weights
    uv run pitchlab-export-weights --models-dir ../models/formant
    uv run pitchlab-export-weights --input build-dg/models/formant_model_48000.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import struct
import sys
from pathlib import Path

N_IN = 65          # 64 normierte Quell-Koeffizienten + Pitchfaktor
N_COEF = 64        # k1..k64
EXPECTED_FEATURES = [f"z_k{i}" for i in range(1, N_COEF + 1)] + ["log2_f0_ratio"]


def _repo_root() -> Path:
    """Projektwurzel: ml/src/pitchlab_ml/export_weights.py -> parents[3]."""
    return Path(__file__).resolve().parents[3]


def display_name(stem: str) -> str:
    """Dateistamm -> Anzeigename (``_`` -> Leerzeichen)."""
    return stem.replace("_", " ")


def _model_sort_key(path: Path):
    stem = path.stem
    return (0 if stem.lower() == "default" else 1, stem.lower(), stem)


def collect_models(models_dir: Path, single: Path | None) -> list[Path]:
    if single is not None:
        if not single.is_file():
            raise SystemExit(f"Fehler: Modell nicht gefunden: {single}")
        return [single]
    if not models_dir.is_dir():
        raise SystemExit(f"Fehler: Modell-Verzeichnis nicht gefunden: {models_dir}")
    files = sorted(models_dir.glob("*.json"), key=_model_sort_key)
    if not files:
        raise SystemExit(f"Fehler: keine *.json in {models_dir}")
    return files


def _check_model(model: dict, path: Path) -> list[dict]:
    """Form und Schichtfolge pruefen; gibt die dense-Schichten zurueck."""
    errors: list[str] = []
    if model.get("format") != "pitchlab-formant-mlp":
        errors.append(f"unerwartetes Format: {model.get('format')!r}")
    if model.get("in_shape") != [N_IN]:
        errors.append(f"in_shape {model.get('in_shape')} != [{N_IN}]")
    if model.get("out_shape") != [N_COEF]:
        errors.append(f"out_shape {model.get('out_shape')} != [{N_COEF}]")
    if model.get("feature_order") != EXPECTED_FEATURES:
        errors.append("feature_order passt nicht zum C-Kern")
    for key in ("input_mean", "input_std", "center_mean", "center_std"):
        if len(model.get(key, [])) != (N_IN if key.startswith("input") else N_COEF):
            errors.append(f"{key} hat die falsche Laenge")

    layers = model.get("layers", [])
    dense: list[dict] = []
    expect_dense = True
    for layer in layers:
        kind = layer.get("type")
        if expect_dense:
            if kind != "dense":
                errors.append(f"Schichtfolge: dense erwartet, {kind!r} gefunden")
                break
            if layer.get("layout") != "[eingang][ausgang]":
                errors.append(f"Schicht {layer.get('name')}: layout ungueltig")
            dense.append(layer)
        elif kind != "tanh":
            errors.append(f"Schichtfolge: tanh erwartet, {kind!r} gefunden")
            break
        expect_dense = not expect_dense

    if not dense:
        errors.append("keine dense-Schichten gefunden")
    else:
        dims = [len(d.get("weights", [])) for d in dense]
        outs = [len(d.get("weights", [[0]])[0]) for d in dense]
        if [dims[0], *outs] != [65, 64, 128, 64, 64]:
            errors.append(f"Schichtformen {[dims[0], *outs]} != [65,64,128,64,64]")
        for idx in range(1, len(dense)):
            if dims[idx] != outs[idx - 1]:
                errors.append(f"Schicht {idx}: Eingang passt nicht zur Vorschicht")
        for idx, d in enumerate(dense):
            if len(d.get("bias", [])) != outs[idx]:
                errors.append(f"Schicht {idx}: bias-Laenge passt nicht")
            for row in d.get("weights", []):
                if len(row) != outs[idx]:
                    errors.append(f"Schicht {idx}: Zeilenlaenge inkonsistent")
                    break
    if errors:
        raise SystemExit(
            f"{path.name} passt nicht zum C-Kern:\n  - " + "\n  - ".join(errors)
        )
    return dense


def _c_float(v: float) -> str:
    if not math.isfinite(v):
        raise SystemExit(f"Modell enthaelt keinen endlichen Wert: {v!r}")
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


def export(models_dir: Path, out_path: Path, single: Path | None = None) -> Path:
    paths = collect_models(models_dir, single)
    models: list[tuple[Path, dict, list[dict]]] = []
    for path in paths:
        model = json.loads(path.read_text(encoding="utf-8"))
        models.append((path, model, _check_model(model, path)))

    lines: list[str] = []
    lines.append("/*")
    lines.append(" * PitchLab - Multi-Modell-Registry der Formant-Modelle (GENERIERT).")
    lines.append(" *")
    lines.append(" * Erzeugt von ml/src/pitchlab_ml/export_weights.py aus:")
    for path, _, _ in models:
        lines.append(f" *   {path.name}")
    lines.append(" * NICHT von Hand bearbeiten - nach einem neuen Training neu erzeugen.")
    lines.append(" *")
    lines.append(" * Modellnamen stehen in JEDEM Build bereit; die Float-Arrays nur bei")
    lines.append(" * PL_ENABLE_FORMANT_NN. Ein Modellwechsel tauscht nur einen const-Zeiger.")
    lines.append(" */")
    lines.append("")
    lines.append("#ifndef PL_FORMANT_WEIGHTS_H_INCLUDED")
    lines.append("#define PL_FORMANT_WEIGHTS_H_INCLUDED")
    lines.append("")
    lines.append(f"#define PL_FNN_MODEL_COUNT ( {len(models)} )")
    for idx, (path, _, _) in enumerate(models):
        lines.append(f'#define PL_FNN_NAME_{idx} "{display_name(path.stem)}"')
    names = ", ".join(f"PL_FNN_NAME_{i}" for i in range(len(models)))
    lines.append("static const char* const "
                 "PL_FNN_MODEL_NAMES[PL_FNN_MODEL_COUNT] = {")
    lines.append("    " + names + ",")
    lines.append("};")
    lines.append("")
    lines.append("#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN")
    lines.append("")

    _, first, first_dense = models[0]
    n_in = len(first_dense[0]["weights"])
    n_out = len(first_dense[-1]["weights"][0])
    n_dense = len(first_dense)
    n_params = sum(
        len(d["weights"]) * len(d["weights"][0]) + len(d["bias"]) for d in first_dense
    )
    first_flat: list[list[float]] = []
    for d in first_dense:
        first_flat.append([float(v) for row in d["weights"] for v in row])
        first_flat.append([float(v) for v in d["bias"]])
    for key in ("input_mean", "input_std", "center_mean", "center_std"):
        first_flat.append([float(v) for v in first[key]])
    digest = _sha256(first_flat)

    lines.append(f"#define PL_FNN_RATE            ( {int(first.get('rate', 0))} )")
    lines.append(f"#define PL_FNN_IN              ( {n_in} )")
    lines.append(f"#define PL_FNN_OUT             ( {n_out} )")
    lines.append(f"#define PL_FNN_DENSE_LAYERS    ( {n_dense} )")
    lines.append(f"#define PL_FNN_PARAM_COUNT     ( {n_params} )")
    lines.append(f"#define PL_FNN_MAX_WIDTH       ( 128 )")
    lines.append(f'#define PL_FNN_SHA256          "{digest}"')
    lines.append("")
    lines.append("typedef struct PL_FormantModelWeights {")
    lines.append("    const char*  name;")
    lines.append("    const float* inMean;")
    lines.append("    const float* inStd;")
    lines.append("    const float* outMean;")
    lines.append("    const float* outStd;")
    lines.append("    const float* w0;")
    lines.append("    const float* b0;")
    lines.append("    const float* w1;")
    lines.append("    const float* b1;")
    lines.append("    const float* w2;")
    lines.append("    const float* b2;")
    lines.append("    const float* w3;")
    lines.append("    const float* b3;")
    lines.append("} PL_FormantModelWeights;")
    lines.append("")

    for idx, (path, model, dense) in enumerate(models):
        lines.append(f"/* Modell {idx}: {display_name(path.stem)} ({path.name}) */")
        lines.append(f"static const float pl_fnn_m{idx}_input_mean[PL_FNN_IN] = {{")
        lines.append(_fmt([float(v) for v in model["input_mean"]]))
        lines.append("};")
        lines.append(f"static const float pl_fnn_m{idx}_input_std[PL_FNN_IN] = {{")
        lines.append(_fmt([float(v) for v in model["input_std"]]))
        lines.append("};")
        lines.append(f"static const float pl_fnn_m{idx}_center_mean[PL_FNN_OUT] = {{")
        lines.append(_fmt([float(v) for v in model["center_mean"]]))
        lines.append("};")
        lines.append(f"static const float pl_fnn_m{idx}_center_std[PL_FNN_OUT] = {{")
        lines.append(_fmt([float(v) for v in model["center_std"]]))
        lines.append("};")
        for layer_idx, d in enumerate(dense):
            weights = [float(v) for row in d["weights"] for v in row]
            bias = [float(v) for v in d["bias"]]
            lines.append(
                f"static const float pl_fnn_m{idx}_w{layer_idx}[{len(weights)}] = {{"
            )
            lines.append(_fmt(weights, per_line=6))
            lines.append("};")
            lines.append(
                f"static const float pl_fnn_m{idx}_b{layer_idx}[{len(bias)}] = {{"
            )
            lines.append(_fmt(bias, per_line=6))
            lines.append("};")
        lines.append("")

    lines.append("static const PL_FormantModelWeights "
                 "PL_FNN_MODELS[PL_FNN_MODEL_COUNT] = {")
    for idx in range(len(models)):
        lines.append(
            "    { PL_FNN_NAME_%d, pl_fnn_m%d_input_mean, pl_fnn_m%d_input_std, "
            "pl_fnn_m%d_center_mean, pl_fnn_m%d_center_std, "
            "pl_fnn_m%d_w0, pl_fnn_m%d_b0, pl_fnn_m%d_w1, pl_fnn_m%d_b1, "
            "pl_fnn_m%d_w2, pl_fnn_m%d_b2, pl_fnn_m%d_w3, pl_fnn_m%d_b3 },"
            % (idx, idx, idx, idx, idx, idx, idx, idx, idx, idx, idx, idx, idx)
        )
    lines.append("};")
    lines.append("")
    lines.append("#endif /* PL_ENABLE_FORMANT_NN */")
    lines.append("")
    lines.append("#endif /* PL_FORMANT_WEIGHTS_H_INCLUDED */")
    lines.append("")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines), encoding="utf-8")
    return out_path


def build_parser() -> argparse.ArgumentParser:
    root = _repo_root()
    p = argparse.ArgumentParser(
        prog="pitchlab-export-weights",
        description=("Exportiert alle Formant-Modelle aus models/formant/ als "
                     "C-Header fuer den DSP-Kern (PL_ENABLE_FORMANT_NN)."),
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--models-dir", type=Path,
                   default=root / "models" / "formant",
                   help="Verzeichnis mit *.json (ein Modell je Datei)")
    p.add_argument("--input", type=Path, default=None,
                   help="Optional: nur diese eine Modell-JSON exportieren")
    p.add_argument("--out", type=Path,
                   default=root / "src" / "dsp" / "pl_formant_weights.h",
                   help="Ziel-Header")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        path = export(args.models_dir, args.out, args.input)
    except SystemExit as exc:
        print(str(exc), file=sys.stderr)
        return 2
    print(f"geschrieben: {path} ({path.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
