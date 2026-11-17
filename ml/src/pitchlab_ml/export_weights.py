"""Exportiert ein trainiertes Formant-Modell als C-Header (WP-75).

Liest ``formant_model_<rate>.json`` (v3-Format, siehe ``train.py``) und
schreibt ein ``static const float``-Array nach
``src/dsp/pl_formant_weights.h``. Der DSP-Kern bindet den Header nur bei
gesetztem ``PL_ENABLE_FORMANT_NN`` ein; es gibt damit keine Laufzeit-
Abhaengigkeit von Python, kein JSON-Parsing und keine Allokation.

Die Pruefung ist bewusst streng: Schichtfolge, Ein-/Ausgangsform und die
Reihenfolge der Merkmale muessen zum C-Kern passen. Ein stiller Mismatch
wuerde das Audio zerschiessen, deshalb bricht das Skript bei Abweichung ab.

Aufruf::

    uv run pitchlab-export-weights
    uv run pitchlab-export-weights --model build-dg/models/formant_model_48000.json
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


def _check_model(model: dict) -> list[dict]:
    """Form und Schichtfolge pruefen; gibt die dense-Schichten zurueck."""
    errors: list[str] = []
    if model.get("format") != "pitchlab-formant-mlp":
        errors.append(f"unerwartetes Format: {model.get('format')!r}")
    if model.get("in_shape") != [N_IN]:
        errors.append(f"in_shape {model.get('in_shape')} != [{N_IN}]")
    if model.get("out_shape") != [N_COEF]:
        errors.append(f"out_shape {model.get('out_shape')} != [{N_COEF}]")
    if model.get("feature_order") != EXPECTED_FEATURES:
        errors.append(
            "feature_order passt nicht zum C-Kern: "
            f"{model.get('feature_order')}"
        )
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
                errors.append(
                    f"Schicht {layer.get('name')}: layout "
                    f"{layer.get('layout')!r} != '[eingang][ausgang]'"
                )
            dense.append(layer)
        else:
            if kind != "tanh":
                errors.append(f"Schichtfolge: tanh erwartet, {kind!r} gefunden")
                break
        expect_dense = not expect_dense

    if not dense:
        errors.append("keine dense-Schichten gefunden")
    else:
        dims = [len(d.get("weights", [])) for d in dense]
        outs = [len(d.get("weights", [[0]])[0]) for d in dense]
        if dims[0] != N_IN:
            errors.append(f"erste Schicht: Eingang {dims[0]} != {N_IN}")
        if outs[-1] != N_COEF:
            errors.append(f"letzte Schicht: Ausgang {outs[-1]} != {N_COEF}")
        for idx in range(1, len(dense)):
            if dims[idx] != outs[idx - 1]:
                errors.append(
                    f"Schicht {idx}: Eingang {dims[idx]} != "
                    f"Ausgang {outs[idx - 1]} der Vorschicht"
                )
        for idx, d in enumerate(dense):
            if len(d.get("bias", [])) != outs[idx]:
                errors.append(f"Schicht {idx}: bias-Laenge passt nicht")
            for row in d.get("weights", []):
                if len(row) != outs[idx]:
                    errors.append(f"Schicht {idx}: Zeilenlaenge inkonsistent")
                    break
    if errors:
        raise SystemExit("Modell passt nicht zum C-Kern:\n  - " + "\n  - ".join(errors))
    return dense


def _c_float(v: float) -> str:
    """C-Literal mit float-Suffix; ganze Zahlen bekommen einen Dezimalpunkt
    (``1f`` waere in C kein gueltiges float-Literal, ``1.0f`` schon)."""
    if not math.isfinite(v):
        raise SystemExit(f"Modell enthaelt keinen endlichen Wert: {v!r}")
    s = f"{v:.9g}"
    if "." not in s and "e" not in s and "E" not in s:
        s += ".0"
    return s + "f"


def _fmt(values: list[float], per_line: int = 8) -> str:
    """Werte als C-Array-Body, 9 signifikante Stellen (float32-Rundlauf)."""
    parts = [_c_float(v) for v in values]
    lines = []
    for start in range(0, len(parts), per_line):
        lines.append("    " + ", ".join(parts[start:start + per_line]) + ",")
    return "\n".join(lines)


def _sha256(arrays: list[list[float]]) -> str:
    """Pruefsumme ueber die float32-Bytes in fester Reihenfolge."""
    h = hashlib.sha256()
    for arr in arrays:
        for v in arr:
            h.update(struct.pack("<f", struct.unpack("<f", struct.pack("<f", v))[0]))
    return h.hexdigest()


def export(model_path: Path, out_path: Path) -> Path:
    model = json.loads(model_path.read_text(encoding="utf-8"))
    dense = _check_model(model)

    # Alle float32-Werte in fester Reihenfolge einsammeln (fuer die Pruefsumme).
    flat_lists: list[list[float]] = []
    layer_arrays: list[tuple[list[float], list[float]]] = []
    for d in dense:
        weights = [float(v) for row in d["weights"] for v in row]
        bias = [float(v) for v in d["bias"]]
        layer_arrays.append((weights, bias))
        flat_lists.extend([weights, bias])
    for key in ("input_mean", "input_std", "center_mean", "center_std"):
        flat_lists.append([float(v) for v in model[key]])
    digest = _sha256(flat_lists)

    n_in = len(dense[0]["weights"])
    n_out = len(dense[-1]["weights"][0])
    n_dense = len(dense)
    n_params = sum(len(w) + len(b) for w, b in layer_arrays)
    # Schichtformen fuer die generische Schleife im C-Kern.
    dims = [len(d["weights"]) for d in dense]
    outs = [len(d["weights"][0]) for d in dense]

    lines: list[str] = []
    lines.append("/*")
    lines.append(" * PitchLab - WP-75: Gewichte des Formant-Mappings (GENERIERT).")
    lines.append(" *")
    lines.append(" * Erzeugt von ml/src/pitchlab_ml/export_weights.py aus")
    lines.append(f" *   {model_path.name}  (Rate {model.get('rate')} Hz)")
    lines.append(" * NICHT von Hand bearbeiten - nach einem neuen Training neu erzeugen.")
    lines.append(" *")
    lines.append(" * Anordnung wie im JSON und wie bei RTNeural: [eingang][ausgang].")
    lines.append(" * Der C-Kern rechnet out[j] = sum_i x[i] * w[i*out + j] + b[j].")
    lines.append(" *")
    lines.append(f" * Eingang ({n_in}): z_k1..z_k{n_out} = (k - center_mean) / center_std,")
    lines.append(" *               dann log2(f0_ziel / f0_quelle) in Oktaven.")
    lines.append(f" * Ausgang ({n_out}): Differenz der normierten Koeffizienten;")
    lines.append(" *               z_ziel = z_quelle + Ausgang, k_ziel = z_ziel*std+mean.")
    lines.append(" */")
    lines.append("")
    lines.append("#ifndef PL_FORMANT_WEIGHTS_H_INCLUDED")
    lines.append("#define PL_FORMANT_WEIGHTS_H_INCLUDED")
    lines.append("")
    lines.append(f"#define PL_FNN_RATE            ( {int(model.get('rate', 0))} )")
    lines.append(f"#define PL_FNN_IN              ( {n_in} )")
    lines.append(f"#define PL_FNN_OUT             ( {n_out} )")
    lines.append(f"#define PL_FNN_DENSE_LAYERS    ( {n_dense} )")
    lines.append(f"#define PL_FNN_PARAM_COUNT     ( {n_params} )")
    lines.append(f"#define PL_FNN_MAX_WIDTH       ( {max(outs)} )")
    lines.append(f'#define PL_FNN_SHA256          "{digest}"')
    lines.append("")
    lines.append("/* Schichtformen: Eingang und Ausgang je dense-Schicht. Der C-Kern")
    lines.append(" * rechnet die Schleife generisch darueber, damit ein anderes Netz nur")
    lines.append(" * einen neuen Header braucht. */")
    lines.append("static const int pl_fnn_layer_in[PL_FNN_DENSE_LAYERS] = {")
    lines.append("    " + ", ".join(str(d) for d in dims) + ",")
    lines.append("};")
    lines.append("static const int pl_fnn_layer_out[PL_FNN_DENSE_LAYERS] = {")
    lines.append("    " + ", ".join(str(o) for o in outs) + ",")
    lines.append("};")
    lines.append("")
    lines.append("static const float pl_fnn_center_mean[PL_FNN_OUT] = {")
    lines.append(_fmt([float(v) for v in model["center_mean"]]))
    lines.append("};")
    lines.append("static const float pl_fnn_center_std[PL_FNN_OUT] = {")
    lines.append(_fmt([float(v) for v in model["center_std"]]))
    lines.append("};")
    lines.append("static const float pl_fnn_input_mean[PL_FNN_IN] = {")
    lines.append(_fmt([float(v) for v in model["input_mean"]]))
    lines.append("};")
    lines.append("static const float pl_fnn_input_std[PL_FNN_IN] = {")
    lines.append(_fmt([float(v) for v in model["input_std"]]))
    lines.append("};")
    lines.append("")
    for idx, (weights, bias) in enumerate(layer_arrays):
        lines.append(f"static const float pl_fnn_w{idx + 1}[{len(weights)}] = {{")
        lines.append(_fmt(weights, per_line=6))
        lines.append("};")
        lines.append(f"static const float pl_fnn_b{idx + 1}[{len(bias)}] = {{")
        lines.append(_fmt(bias, per_line=6))
        lines.append("};")
        lines.append("")
    lines.append("/* Zeigertabellen fuer die generische Schichtschleife im C-Kern. */")
    lines.append("static const float* const pl_fnn_layer_w[PL_FNN_DENSE_LAYERS] = {")
    lines.append("    " + ", ".join(f"pl_fnn_w{i + 1}" for i in range(n_dense)) + ",")
    lines.append("};")
    lines.append("static const float* const pl_fnn_layer_b[PL_FNN_DENSE_LAYERS] = {")
    lines.append("    " + ", ".join(f"pl_fnn_b{i + 1}" for i in range(n_dense)) + ",")
    lines.append("};")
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
        description=("Exportiert formant_model_<rate>.json als C-Header fuer "
                     "den DSP-Kern (PL_ENABLE_FORMANT_NN)."),
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--model", type=Path,
                   default=root / "build-dg" / "models" / "formant_model_48000.json",
                   help="Modell-JSON aus pitchlab-train")
    p.add_argument("--out", type=Path,
                   default=root / "src" / "dsp" / "pl_formant_weights.h",
                   help="Ziel-Header")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if not args.model.is_file():
        print(f"Fehler: Modell nicht gefunden: {args.model}", file=sys.stderr)
        return 2
    try:
        path = export(args.model, args.out)
    except SystemExit as exc:
        print(str(exc), file=sys.stderr)
        return 2
    print(f"geschrieben: {path} ({path.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
