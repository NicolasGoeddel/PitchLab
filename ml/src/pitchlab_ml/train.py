"""Training des neuronalen Formant-Mappings fuer WP-75 (v3: Huellen-Loss).

Liest den Paar-Index aus ``prepare.py`` (``frames_<rate>.npz``,
``pairs_<rate>.npz``, ``stats_<rate>.json``), trainiert je Abtastrate ein
kleines MLP und schreibt ein selbstbeschreibendes JSON-Modell, das der C-Kern
spaeter ohne Fremdbibliothek lesen kann.

Paradigma v3:
  * Das Netz sagt die *Differenz* der normierten Koeffizienten voraus
    (``z_ziel = z_quelle + netz(x)``).
  * Der Verlust liegt **ausschliesslich auf der spektralen Huellkurve in dB**
    (Levinson-Durbin in torch, also differenzierbar), nicht auf den
    Koeffizienten. Damit wird direkt der Klang optimiert.
  * Kein Energie-Term mehr: Pegel und Form werden gemeinsam gelernt.
  * Referenz ist der Huellenfehler der Nullinie (Quelle unveraendert).

Aufruf::

    uv run pitchlab-train --rate 48000
    uv run pitchlab-train --rate all --epochs 1500 --verbose
"""

from __future__ import annotations

import argparse
import atexit
import json
import sys
import time
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn

# --------------------------------------------------------------------------- #
# Konstanten
# --------------------------------------------------------------------------- #

RATES = (44100, 48000, 96000)
RATE_CHOICES = (*[str(r) for r in RATES], "all")

# WP-75: Der C-Kern liefert 64 Reflexionskoeffizienten (Lag-Window entfernt,
# Huellenfehler gegen Cepstrum 1,90 dB). Das Netz sieht und liefert den vollen
# Vektor. Die Architektur bleibt bewusst klein (CPU-Inferenz im Audio-Thread):
# 65 -> 64 -> 128 -> 64 -> 64 sind rund 25k Parameter.
N_COEF = 64          # Koeffizienten k1..k64 (Reflexionskoeffizienten)
N_FEATURES = N_COEF + 1   # 64 Quell-Koeffizienten + 1 Pitch-Faktor
HIDDEN_SIZES = (64, 128, 64)   # versteckte Schichten

ENV_N_FREQS = 40     # Frequenzstutzstellen fuer den dB-Huellenfehler
ENV_F_MIN_HZ = 100.0
ENV_F_NYQ_FRACTION = 0.45   # obere Stutzstelle als Anteil der Abtastrate

VAL_BATCH = 8192     # Validierung darf gross rechnen (kein Gradient)
HULL_CHUNK = 20000   # Blockgroesse der numpy-Huellenberechnung

_DB_CLAMP = 200.0
_EPS = 1e-12


# --------------------------------------------------------------------------- #
# Hilfsfunktionen (numpy)
# --------------------------------------------------------------------------- #

def _repo_root() -> Path:
    """Projektwurzel: ml/src/pitchlab_ml/train.py -> parents[3]."""
    return Path(__file__).resolve().parents[3]


def _reflection_to_direct(k: np.ndarray) -> np.ndarray:
    """Reflexions- zu Direktform-Koeffizienten (step-up-Rekursion).

    ``k`` hat die Form ``(n, order)``; Rueckgabe ``(n, order+1)`` mit
    ``a[:, 0] = 1`` und ``A(z) = 1 - sum_{j>=1} a_j z^-j``. Die Vorzeichen
    entsprechen ``lpc_from_reflection()`` in ``src/dsp/pl_lpc.c``.
    """
    n, order = k.shape
    cur = np.zeros((n, order + 1), dtype=np.float64)
    cur[:, 0] = 1.0
    for i in range(1, order + 1):
        nxt = cur.copy()
        nxt[:, i] = k[:, i - 1]
        for j in range(1, i):
            nxt[:, j] = cur[:, j] - k[:, i - 1] * cur[:, i - j]
        cur = nxt
    return cur


def _envelope_db(
    k_coef: np.ndarray,
    freqs_hz: np.ndarray,
    rate: int,
    chunk: int = HULL_CHUNK,
) -> tuple[np.ndarray, int]:
    """Spektralhuellkurve in dB aus Reflexionskoeffizienten.

    ``k_coef`` ist ``(n, 12)``; Rueckgabe ``(n, len(freqs_hz))`` mit
    ``-20*log10(|A(e^jw)|)``. Numerisch heikle Faelle (Pole nahe oder
    ausserhalb des Einheitskreises, ``|k| >= 1``) werden auf einen endlichen
    dB-Bereich begrenzt und als Zahl zurueckgemeldet; es entstehen keine NaNs.
    """
    n, order = k_coef.shape
    w = 2.0 * np.pi * np.asarray(freqs_hz, dtype=np.float64) / float(rate)
    kk = np.arange(1, order + 1, dtype=np.float64)
    e = np.exp(-1j * np.outer(w, kk))          # (F, order)
    out = np.empty((n, len(freqs_hz)), dtype=np.float32)
    unstable = 0
    for start in range(0, n, chunk):
        block = k_coef[start:start + chunk].astype(np.float64)
        unstable += int((np.abs(block) >= 1.0).any(axis=1).sum())
        a = _reflection_to_direct(block)       # (m, order+1)
        a_sum = e @ a[:, 1:].T                 # (F, m)
        a_full = 1.0 - a_sum                   # A(e^jw)
        mag = np.maximum(np.abs(a_full), _EPS)
        db = -20.0 * np.log10(mag)             # (F, m)
        out[start:start + chunk] = np.clip(db.T, -_DB_CLAMP, _DB_CLAMP)
    return out, unstable


def _envelope_stats(db_pred: np.ndarray, db_target: np.ndarray) -> dict:
    """dB-Huellenfehler zerlegt in Betrag, Pegel (Offset) und Form."""
    err = db_pred.astype(np.float64) - db_target.astype(np.float64)
    off = err.mean(axis=1)
    return {
        "mittel_db": float(np.abs(err).mean()),
        "median_db": float(np.median(np.abs(err))),
        "bias_db": float(err.mean()),
        "offset_abs_db": float(np.abs(off).mean()),
        "form_db": float(np.abs(err - off[:, None]).mean()),
        "p90_db": float(np.quantile(np.abs(err), 0.9)),
    }


def _pair_weights(path_id: np.ndarray, src: np.ndarray, mode: str) -> np.ndarray:
    """Paargewicht: jede Datei zaehlt gleich viel, danach Mittelwert 1."""
    if mode == "none" or src.size == 0:
        return np.ones(src.shape[0], dtype=np.float32)
    pid = path_id[src]
    n_paths = int(pid.max()) + 1
    counts = np.bincount(pid, minlength=n_paths).astype(np.float64)
    w = 1.0 / counts[pid]
    w *= w.size / w.sum()
    return w.astype(np.float32)


# --------------------------------------------------------------------------- #
# Huellen-Loss in torch (differenzierbar)
# --------------------------------------------------------------------------- #

def _direct_from_reflection_torch(k: torch.Tensor) -> torch.Tensor:
    """``k`` (B, order) -> Direktform ``a`` (B, order+1) mit ``a[:,0] = 1``.

    Schrittweise Rekursion (step-up) ueber die Batch-Achse. Frueher wurde
    daraus ein Zwischentensor ``(B, order, order+1, order+1)`` gebaut - bei
    Ordnung 64 sind das 4,4 GB pro 4096er-Batch. Diese Form braucht nur
    ``O(B * order)`` Speicher und erlaubt deshalb grosse Batches.
    """
    batch, order = k.shape
    cur = torch.cat([
        torch.ones(batch, 1, device=k.device, dtype=k.dtype),
        torch.zeros(batch, order, device=k.device, dtype=k.dtype),
    ], dim=1)
    for i in range(1, order + 1):
        ki = k[:, i - 1].unsqueeze(-1)
        if i > 1:
            mirrored = cur[:, 1:i].flip(-1)
            head = torch.cat([cur[:, :1],
                              cur[:, 1:i] - ki * mirrored,
                              ki], dim=1)
            cur = torch.cat([head, cur[:, i + 1:]], dim=1)
        else:
            cur = torch.cat([cur[:, :1], ki], dim=1)
    return cur


def _hull_db_torch(
    k: torch.Tensor,
    e: torch.Tensor,
) -> torch.Tensor:
    """dB-Huellkurve ``(B, F)`` aus Reflexionskoeffizienten ``(B, order)``."""
    a = _direct_from_reflection_torch(k)
    # e ist (F, 12) mit e[f, l] = exp(-j (l+1) w_f)
    a_sum = torch.matmul(a[:, 1:].to(e.dtype), e.transpose(0, 1))  # (B, F)
    mag = (1.0 - a_sum).abs().clamp_min(_EPS)
    db = -20.0 * torch.log10(mag)
    return torch.clamp(db, -_DB_CLAMP, _DB_CLAMP)


# --------------------------------------------------------------------------- #
# Modell
# --------------------------------------------------------------------------- #

class FormantMLP(nn.Module):
    """65 -> 64 -> 128 -> 64 (tanh) -> 64, lineare Ausgabe der Differenz."""

    def __init__(self, n_in: int = N_FEATURES,
                 hidden_sizes: tuple[int, ...] = HIDDEN_SIZES,
                 n_out: int = N_COEF) -> None:
        super().__init__()
        self.body = nn.ModuleList()
        self.hidden_sizes = tuple(hidden_sizes)
        prev = n_in
        for h in self.hidden_sizes:
            self.body.append(nn.Linear(prev, h))
            prev = h
        self.out = nn.Linear(prev, n_out)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        h = x
        for layer in self.body:
            h = torch.tanh(layer(h))
        return self.out(h)


# --------------------------------------------------------------------------- #
# Daten laden
# --------------------------------------------------------------------------- #

def _load_rate(rate: int, pairs_dir: Path) -> dict:
    frames_path = pairs_dir / f"frames_{rate}.npz"
    pairs_path = pairs_dir / f"pairs_{rate}.npz"
    if not frames_path.is_file() or not pairs_path.is_file():
        raise FileNotFoundError(
            f"Paar-Index fehlt fuer {rate}: erwartet {frames_path} und "
            f"{pairs_path}. Zuerst 'uv run pitchlab-prepare' ausfuehren."
        )
    with np.load(frames_path) as frames:
        k = frames["k"].astype(np.float32)
        f0 = frames["f0"].astype(np.float64)
        path_id = frames["path_id"].astype(np.int64)
    with np.load(pairs_path) as pairs:
        src = pairs["src"].astype(np.int64)
        tgt = pairs["tgt"].astype(np.int64)
        split = pairs["split"].astype(np.int8)

    # Normalisierung aus dem Trainingsanteil derselben Rate.
    stats_path = pairs_dir / f"stats_{rate}.json"
    mean = np.empty(0, dtype=np.float32)
    std = np.empty(0, dtype=np.float32)
    if stats_path.is_file():
        stats = json.loads(stats_path.read_text(encoding="utf-8"))
        coef = stats.get("koeffizienten", {})
        mean = np.asarray(coef.get("mittelwert", []), dtype=np.float32)
        std = np.asarray(coef.get("streuung", []), dtype=np.float32)
    if mean.shape[0] != N_COEF or std.shape[0] != N_COEF:
        # Fallback: direkt aus den Trainingsframes rechnen.
        train_frames = np.unique(np.concatenate(
            [src[split == 0], tgt[split == 0]]
        )) if src.size else np.empty(0, dtype=np.int64)
        k_train = k[train_frames].astype(np.float64)
        mean = k_train.mean(axis=0).astype(np.float32)
        std = k_train.std(axis=0).astype(np.float32)
    std = np.where(std < 1e-8, 1.0, std).astype(np.float32)

    # Merkmale: normierte Quell-Koeffizienten + Pitchfaktor in Oktaven.
    z_src = ((k[src] - mean) / std).astype(np.float32)
    z_tgt = ((k[tgt] - mean) / std).astype(np.float32)
    f0_src = np.maximum(f0[src], 1e-3)
    f0_tgt = np.maximum(f0[tgt], 1e-3)
    pitch = np.log2(f0_tgt / f0_src).astype(np.float32)
    x = np.concatenate([z_src, pitch[:, None]], axis=1).astype(np.float32)

    n_frames = int(k.shape[0])
    # WP-75: Mit Ordnung 64 belegt k allein 1,5 GB (5,8 Mio Frames x 64);
    # ab hier wird es nicht mehr gebraucht.
    del k, f0

    return {
        "x": x, "z_src": z_src, "z_tgt": z_tgt,
        "split": split, "path_id": path_id, "src": src,
        "mean": mean, "std": std,
        "n_frames": n_frames,
    }


# --------------------------------------------------------------------------- #
# Export und Rueckpruefung
# --------------------------------------------------------------------------- #

def _export_model(model: FormantMLP, data: dict, rate: int,
                  path: Path) -> dict:
    """Modell als selbstbeschreibendes JSON ablegen (RTNeural-Anordnung)."""
    sd = {name: tensor.detach().cpu().numpy()
          for name, tensor in model.state_dict().items()}
    layers: list[dict] = []
    for idx, _ in enumerate(model.body):
        weights = sd[f"body.{idx}.weight"].astype(np.float64)  # [aus][ein]
        bias = sd[f"body.{idx}.bias"].astype(np.float64)
        layers.append({
            "name": f"dense{idx + 1}",
            "type": "dense",
            # [eingang][ausgang]: Zeile i enthaelt die Gewichte des
            # Eingangsneurons i zu allen Ausgangsneuronen. Entspricht der
            # RTNeural-Konvention und erlaubt spaeteren Tausch.
            "layout": "[eingang][ausgang]",
            "weights": weights.T.tolist(),
            "bias": bias.tolist(),
        })
        layers.append({"name": f"tanh{idx + 1}", "type": "tanh"})
    weights = sd["out.weight"].astype(np.float64)
    bias = sd["out.bias"].astype(np.float64)
    layers.append({
        "name": "out", "type": "dense", "layout": "[eingang][ausgang]",
        "weights": weights.T.tolist(), "bias": bias.tolist(),
    })

    k_mean = data["mean"].astype(float).tolist()
    k_std = data["std"].astype(float).tolist()
    export = {
        "format": "pitchlab-formant-mlp",
        "version": 3,
        "rate": int(rate),
        "in_shape": [N_FEATURES],
        "out_shape": [N_COEF],
        "layer_layout": "[eingang][ausgang]",
        "skip_connection": "z_ziel = z_quelle + netz(x)",
        "hidden_activation": "tanh",
        "n_hidden_layers": len(model.body),
        "feature_order": (
            [f"z_k{i}" for i in range(1, N_COEF + 1)]
            + ["log2_f0_ratio"]
        ),
        "feature_doku": (
            "13 Merkmale: z_k1..z_k12 = (k - center_mean) / center_std der "
            "Quell-Koeffizienten; log2_f0_ratio = log2(f0_ziel / f0_quelle) "
            "in Oktaven. Ausgabe = Differenz der normierten Ziel- und "
            "Quell-Koeffizienten."
        ),
        "input_mean": (k_mean + [0.0]),
        "input_std": (k_std + [1.0]),
        "center_mean": k_mean,
        "center_std": k_std,
        "layers": layers,
    }
    with path.open("w", encoding="utf-8") as fh:
        json.dump(export, fh, ensure_ascii=False, indent=1)
    return export


def _numpy_forward(export: dict, x: np.ndarray) -> np.ndarray:
    """Vorwaertspassage von Hand in numpy (ohne torch)."""
    h = np.asarray(x, dtype=np.float64)
    for layer in export["layers"]:
        if layer["type"] == "dense":
            w = np.asarray(layer["weights"], dtype=np.float64)  # [ein][aus]
            b = np.asarray(layer["bias"], dtype=np.float64)
            h = h @ w + b
        elif layer["type"] == "tanh":
            h = np.tanh(h)
    return h


def _verify_export(model: FormantMLP, export: dict, x: np.ndarray,
                   tol: float = 1e-5) -> dict:
    """Export rueckladen und numpy gegen torch pruefen (500 Zufallseingaben)."""
    n = min(500, x.shape[0])
    rng = np.random.default_rng(0)
    idx = rng.choice(x.shape[0], size=n, replace=False)
    xs = x[idx]
    dev = next(model.parameters()).device
    model.eval()
    with torch.no_grad():
        torch_out = model(torch.from_numpy(xs).to(dev)).cpu().numpy()
    np_out = _numpy_forward(export, xs)
    diff = np.abs(np_out - torch_out)
    return {
        "n_pruef": int(n),
        "max_abs_diff": float(diff.max()),
        "mean_abs_diff": float(diff.mean()),
        "toleranz": tol,
        "bestanden": bool(diff.max() < tol),
    }


# --------------------------------------------------------------------------- #
# Training einer Rate
# --------------------------------------------------------------------------- #

def train_rate(rate: int, args: argparse.Namespace) -> dict:
    t_start = time.perf_counter()
    data = _load_rate(rate, args.pairs_dir)
    x = data["x"]
    z_src_all = data["z_src"]
    z_tgt_all = data["z_tgt"]
    split = data["split"]
    src = data["src"]

    train_mask = split == 0
    val_mask = split == 1
    if not train_mask.any() or not val_mask.any():
        raise RuntimeError(
            f"[{rate}] Split leer (Training {int(train_mask.sum())}, "
            f"Validierung {int(val_mask.sum())}) - nichts zu trainieren."
        )

    x_tr = x[train_mask]
    z_src_tr = z_src_all[train_mask]
    z_tgt_tr = z_tgt_all[train_mask].copy()
    src_tr = src[train_mask]
    x_val = x[val_mask]
    z_src_val = z_src_all[val_mask]
    z_tgt_val = z_tgt_all[val_mask]

    # Identity-Paare: Quell-Frame gegen sich selbst (Pitchfaktor 0, Ziel =
    # Quelle). Sie lehren "bei Gleichstand bleibt die Huelle stehen".
    n_identity = 0
    if args.identity_fraction > 0.0:
        n_identity = int(round(args.identity_fraction * x_tr.shape[0]))
    if n_identity > 0:
        pick_rng = np.random.default_rng(args.seed)
        pick = pick_rng.integers(0, x_tr.shape[0], size=n_identity)
        xi = x_tr[pick].copy()
        xi[:, -1] = 0.0
        z_identity = z_src_tr[pick]
        x_tr = np.concatenate([x_tr, xi], axis=0)
        z_src_tr = np.concatenate([z_src_tr, z_identity], axis=0)
        z_tgt_tr = np.concatenate([z_tgt_tr, z_identity], axis=0)
        src_tr = np.concatenate([src_tr, src_tr[pick]])
    w_tr = _pair_weights(data["path_id"], src_tr, args.weighting)

    # WP-75: Die Ziel-Huellen des TRAININGS werden NICHT mehr vorab in numpy
    # gerechnet. Bei Ordnung 64 sind das 5,8 Mio Frames x 64 in float64 (2,9 GB)
    # plus 40 dB-Stuetzwerte (1,9 GB) - ein Block von ein bis zwei Minuten reine
    # CPU-Zeit, bevor die GPU ueberhaupt etwas tut. Die Huelle der Zielwerte
    # entsteht jetzt im Batch auf der GPU (siehe Trainingsschleife).
    # Vorberechnet bleibt nur die Validierungsmenge (757k Zeilen, ~0,6 GB).
    std = data["std"].astype(np.float64)
    mean = data["mean"].astype(np.float64)
    freqs = np.geomspace(ENV_F_MIN_HZ, ENV_F_NYQ_FRACTION * rate, ENV_N_FREQS)
    t_hull = time.perf_counter()
    db_val, uns_val = _envelope_db(
        z_tgt_val.astype(np.float64) * std + mean, freqs, rate)
    db_src_val, _ = _envelope_db(
        z_src_val.astype(np.float64) * std + mean, freqs, rate)
    print(f"[{rate}] Val-Huellen vorberechnet in "
          f"{time.perf_counter() - t_hull:.1f} s "
          f"(instabile Validierungs-Frames: {uns_val})",
          flush=True)

    device = torch.device(
        args.device if args.device != "auto"
        else ("cuda" if torch.cuda.is_available() else "cpu")
    )
    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    torch.backends.cudnn.deterministic = True
    torch.backends.cudnn.benchmark = False
    if device.type == "cuda":
        print(f"[{rate}] CUDA aktiv; deterministische CuDNN-Einstellungen "
              f"kosten etwas Tempo, sichern aber reproduzierbare Laeufe.",
              flush=True)

    dtype = torch.float32
    hidden_sizes = tuple(getattr(args, "hidden_sizes", HIDDEN_SIZES))
    w_rad = 2.0 * np.pi * freqs / float(rate)
    e_np = np.exp(-1j * np.outer(w_rad, np.arange(1, N_COEF + 1)))
    e_t = torch.from_numpy(e_np).to(torch.complex64).to(device)
    std_t = torch.from_numpy(std.astype(np.float32)).to(device)
    mean_t = torch.from_numpy(mean.astype(np.float32)).to(device)

    x_tr_t = torch.from_numpy(x_tr).to(device)
    z_src_tr_t = torch.from_numpy(z_src_tr).to(device)
    z_tgt_tr_t = torch.from_numpy(z_tgt_tr).to(device)
    w_tr_t = torch.from_numpy(w_tr).to(device)
    x_val_t = torch.from_numpy(x_val).to(device)
    z_src_val_t = torch.from_numpy(z_src_val).to(device)
    z_tgt_val_t = torch.from_numpy(z_tgt_val).to(device)
    db_val_t = torch.from_numpy(db_val).to(device)
    db_src_val_t = torch.from_numpy(db_src_val).to(device)
    # WP-75: Die numpy-Originale werden nach dem Kopieren nicht mehr gebraucht
    # (Ordnung 64: x/z_src/z_tgt sind je ~1,5 GB).
    n_train_rows = int(x_tr.shape[0])
    n_val_rows = int(x_val.shape[0])
    # Nur die grossen Trainings-Arrays (je ~1,5 GB) freigeben; die
    # Validierungs-Arrays brauchen die Abschlussmetriken noch.
    del x_tr, z_src_tr, z_tgt_tr, w_tr

    def hull_loss(z_src_b, pred_b, db_b, w_b=None):
        k_pred = (z_src_b + pred_b) * std_t + mean_t
        db_pred = _hull_db_torch(k_pred, e_t)
        err = (db_pred - db_b).abs()
        pair = err.mean(dim=1)
        if w_b is None:
            return pair.mean(), db_pred
        return (pair * w_b).sum() / w_b.sum(), db_pred

    def eval_chunks(x_t, z_src_t):
        """Vorhersage und dB-Huelle blockweise.

        Die Levinson-Matrizen sind ``(B,12,13,13)`` gross; die ganze
        Validierung auf einmal sprengt den GPU-Speicher. ``model`` wird erst
        weiter unten definiert und hier zur Laufzeit aufgeloest.
        """
        preds, dbs = [], []
        for s in range(0, x_t.shape[0], VAL_BATCH):
            pred = model(x_t[s:s + VAL_BATCH])
            k_pred = (z_src_t[s:s + VAL_BATCH] + pred) * std_t + mean_t
            preds.append(pred)
            dbs.append(_hull_db_torch(k_pred, e_t))
        return torch.cat(preds), torch.cat(dbs)

    # Nullinie: Netz liefert 0, die Vorhersage ist die Quelle selbst.
    with torch.no_grad():
        null_loss = float((db_src_val_t - db_val_t).abs().mean())

    model = FormantMLP(hidden_sizes=hidden_sizes).to(device)
    n_params = int(sum(p.numel() for p in model.parameters()))
    opt = torch.optim.Adam(model.parameters(), lr=args.lr,
                           weight_decay=args.weight_decay)
    gen = torch.Generator(device="cpu")
    gen.manual_seed(args.seed)

    print(f"[{rate}] {n_train_rows} Training "
          f"({int(train_mask.sum())} echt + {n_identity} Identity) / "
          f"{int(val_mask.sum())} Validierung, {n_params} Parameter "
          f"({'x'.join(str(h) for h in hidden_sizes)}), Huellen-Loss in dB, "
          f"weight-decay {args.weight_decay}, Nullinie {null_loss:.3f} dB",
          flush=True)

    # Checkpoints: das jeweils beste Modell sofort auf Platte schreiben, damit
    # ein Abbruch (Strg-C, Zeitlimit, Absturz) nicht die gesamte Arbeit kostet.
    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    model_path = out_dir / f"formant_model_{rate}.json"
    meta_path = out_dir / f"formant_model_{rate}.meta.json"

    def write_checkpoint(epoch: int, val_loss: float, train_loss: float) -> None:
        _export_model(model, data, rate, model_path)
        ckpt = {
            "version": 3,
            "status": "checkpoint",
            "rate": rate,
            "epochen_gelaufen": epoch,
            "beste_epoche": epoch,
            "beste_val_db": val_loss,
            "train_db_letzte": train_loss,
            "nullinie_db": null_loss,
            "parameter": n_params,
            "hidden_sizes": list(hidden_sizes),
            "n_hidden_layers": len(hidden_sizes),
            "lr": args.lr,
            "batch_size": args.batch_size,
            "weight_decay": args.weight_decay,
            "identity_fraction": args.identity_fraction,
            "hinweis": ("Zwischenstand (bestes Modell bisher); vollstaendige "
                        "Metriken entstehen nach dem Laufende."),
        }
        meta_path.write_text(json.dumps(ckpt, ensure_ascii=False, indent=1),
                             encoding="utf-8")

    best = {"val_loss": float("inf"), "val_mse": float("inf"),
            "epoch": 0, "state": None}
    patience = 0
    history: list[dict] = []
    epochs_run = 0
    batch = args.batch_size
    n_train = n_train_rows

    for epoch in range(1, args.epochs + 1):
        epochs_run = epoch
        t_epoch = time.perf_counter()
        model.train()
        perm = torch.randperm(n_train, generator=gen).to(device)
        # WP-75: KEINE vollstaendige Permutationskopie mehr. Sie kostete mit
        # Ordnung 64 rund 4 GB GPU-Speicher (65+64+40+1 Werte mal 6 Mio
        # Zeilen) und musste jede Epoche neu geschrieben werden - der Grund
        # fuer CUDA out of memory und die schlechte GPU-Auslastung. Jetzt
        # werden nur die Batch-Indizes gegathert.
        total = torch.zeros((), device=device)
        for start in range(0, n_train, batch):
            idx = perm[start:start + batch]
            xb = x_tr_t[idx]
            zb = z_src_tr_t[idx]
            # Ziel-Huelle im Batch auf der GPU (statt vorab in numpy).
            dbb = _hull_db_torch(z_tgt_tr_t[idx] * std_t + mean_t, e_t)
            wb = w_tr_t[idx]
            pred = model(xb)
            loss, _ = hull_loss(zb, pred, dbb, wb)
            opt.zero_grad(set_to_none=True)
            loss.backward()
            opt.step()
            total += loss.detach() * xb.shape[0]
        train_loss = float(total) / max(n_train, 1)

        model.eval()
        with torch.no_grad():
            _, db_pred_val = eval_chunks(x_val_t, z_src_val_t)
            val_loss = float((db_pred_val - db_val_t).abs().mean())

        history.append({
            "epoche": epoch,
            "train_db": round(train_loss, 4),
            "val_db": round(val_loss, 4),
            "val_db_null": round(null_loss, 4),
        })
        dt_epoch = time.perf_counter() - t_epoch
        print(f"[{rate}] Epoche {epoch:4d} | train {train_loss:.4f} dB | "
              f"val {val_loss:.4f} dB (Null {null_loss:.4f}) | {dt_epoch:.1f} s",
              flush=True)

        if val_loss < best["val_loss"] - 1e-6:
            best = {
                "val_loss": val_loss,
                "epoch": epoch,
                "state": {name: tensor.detach().clone()
                          for name, tensor in model.state_dict().items()},
            }
            patience = 0
            write_checkpoint(epoch, val_loss, train_loss)
            if args.verbose:
                print(f"[{rate}] Checkpoint: Epoche {epoch}, "
                      f"val {val_loss:.4f} dB -> {model_path.name}", flush=True)
        else:
            patience += 1
            if patience >= args.patience:
                print(f"[{rate}] Early Stopping nach Epoche {epoch} "
                      f"(beste Epoche {best['epoch']}, Geduld {args.patience})",
                      flush=True)
                break

    if best["state"] is not None:
        model.load_state_dict(best["state"])
    model.eval()
    with torch.no_grad():
        pred_best, db_pred_val = eval_chunks(x_val_t, z_src_val_t)
        best_val_loss = float((db_pred_val - db_val_t).abs().mean())
        db_pred_np = db_pred_val.cpu().numpy().astype(np.float64)
        dz_best = (pred_best - z_tgt_val_t).cpu().numpy()
        # Normierter MSE bleibt als Diagnose (nicht mehr Trainingsziel).
        best_val_mse = float(np.mean(dz_best.astype(np.float64) ** 2))
        # Pitchfaktor 0: Vorhersage muss nahe der Quelle liegen.
        x_pitch0 = torch.cat(
            [x_val_t[:, :-1], torch.zeros_like(x_val_t[:, :1])], dim=1)
        pred0, db_pred0 = eval_chunks(x_pitch0, z_src_val_t)
        pitch0_delta = float(pred0.abs().mean())
        pitch0_db = float((db_pred0 - db_src_val_t).abs().mean())

    env_model = _envelope_stats(db_pred_np, db_val.astype(np.float64))
    env_null = _envelope_stats(db_src_val.astype(np.float64),
                              db_val.astype(np.float64))

    improvement_db = (1.0 - best_val_loss / null_loss) * 100.0 if null_loss > 0 else 0.0
    improvement_mean = (
        (1.0 - env_model["mittel_db"] / env_null["mittel_db"]) * 100.0
        if env_null["mittel_db"] > 0 else 0.0
    )

    runtime = time.perf_counter() - t_start
    metrics = {
        "version": 3,
        "rate": rate,
        "epochen_gelaufen": epochs_run,
        "beste_epoche": best["epoch"],
        "epochen_limit": args.epochs,
        "patience": args.patience,
        "parameter": n_params,
        "hidden_sizes": list(hidden_sizes),
        "n_hidden_layers": len(hidden_sizes),
        "lr": args.lr,
        "batch_size": args.batch_size,
        "weight_decay": args.weight_decay,
        "weighting": args.weighting,
        "identity_fraction": args.identity_fraction,
        "verlust": "mean|dB-Huelle Vorhersage - Ziel|",
        "seed": args.seed,
        "device": str(device),
        "paare": {
            "training": n_train_rows,
            "training_echt": int(train_mask.sum()),
            "training_identity": int(n_identity),
            "validierung": int(val_mask.sum()),
        },
        "validierung": {
            "db_huelle": best_val_loss,
            "mse_normiert": best_val_mse,
        },
        "nullinie": {
            "db_huelle": null_loss,
            "mse_normiert": float(np.mean(
                (z_src_val.astype(np.float64) - z_tgt_val.astype(np.float64)) ** 2)),
        },
        "verbesserung_prozent_db": improvement_db,
        "verbesserung_prozent_mittelwert": improvement_mean,
        "huellenfehler_db": {
            "modell": env_model,
            "nullinie": env_null,
            "n_freqs": int(ENV_N_FREQS),
            "freq_min_hz": float(freqs[0]),
            "freq_max_hz": float(freqs[-1]),
        },
        "pitch_null_test": {
            "mean_abs_delta": pitch0_delta,
            "db_huelle": pitch0_db,
            "hinweis": ("Bei Pitchfaktor 0: mittlerer Betrag der Netzausgabe "
                        "und mittlerer Huellenfehler gegen die Quelle selbst."),
        },
        "laufzeit_s": round(runtime, 1),
        "history": history,
    }

    # Abschluss-Export; model_path/meta_path sind seit dem Checkpointing oben
    # definiert (dort wird das jeweils beste Modell schon geschrieben).
    metrics["status"] = "final"
    export = _export_model(model, data, rate, model_path)
    with model_path.open("w", encoding="utf-8") as fh:
        json.dump(export, fh, ensure_ascii=False, indent=1)
    # Export erneut laden, damit die Rueckpruefung wirklich die Datei testet.
    with model_path.open("r", encoding="utf-8") as fh:
        reloaded = json.load(fh)
    verify = _verify_export(model, reloaded, x_val)
    metrics["export_pruefung"] = verify
    with meta_path.open("w", encoding="utf-8") as fh:
        json.dump(metrics, fh, ensure_ascii=False, indent=1)

    print(f"[{rate}] fertig: Huelle {best_val_loss:.3f} dB vs Null "
          f"{null_loss:.3f} dB ({improvement_db:+.1f} %), "
          f"Export max diff {verify['max_abs_diff']:.2e}, "
          f"{runtime:.1f} s", flush=True)
    print(f"[{rate}] Modell: {model_path} ({model_path.stat().st_size} B), "
          f"Meta: {meta_path} ({meta_path.stat().st_size} B)", flush=True)

    return metrics


# --------------------------------------------------------------------------- #
# CLI
# --------------------------------------------------------------------------- #

def _parse_hidden_sizes(text: str) -> tuple[int, ...]:
    """``"64,128,64"`` -> ``(64, 128, 64)``."""
    parts = [p.strip() for p in str(text).split(",") if p.strip()]
    if not parts:
        raise argparse.ArgumentTypeError("leere Liste")
    return tuple(int(p) for p in parts)


def build_parser() -> argparse.ArgumentParser:
    root = _repo_root()
    p = argparse.ArgumentParser(
        prog="pitchlab-train",
        description=(
            "Trainiert je Abtastrate ein kleines MLP, das die normierten "
            "Formant-Koeffizienten verschiebt (Differenz zur Quelle). "
            "Verlust ist der dB-Fehler der Spektralhuellkurve. "
            "Raten werden nie gemischt."
        ),
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--rate", choices=RATE_CHOICES, default="all",
                   help="Abtastrate(n); 'all' trainiert 44100, 48000 und 96000")
    p.add_argument("--pairs-dir", type=Path,
                   default=root / "build-dg" / "pairs",
                   help="Verzeichnis mit frames/pairs/stats je Rate")
    p.add_argument("--out-dir", type=Path,
                   default=root / "build-dg" / "models",
                   help="Zielverzeichnis fuer formant_model_<rate>.json")
    p.add_argument("--epochs", type=int, default=1500,
                   help="maximale Epochenzahl")
    p.add_argument("--batch-size", type=int, default=256,
                   help="Paare je Optimierungsschritt")
    p.add_argument("--lr", type=float, default=3e-4,
                   help="Lernrate (Adam); kleiner gegen Overfitting")
    p.add_argument("--weight-decay", type=float, default=1e-4,
                   help="L2-Regularisierung im Optimizer")
    p.add_argument("--hidden-sizes", type=_parse_hidden_sizes,
                   default=HIDDEN_SIZES,
                   help="Neuronen je versteckter Schicht, kommagetrennt")
    p.add_argument("--identity-fraction", type=float, default=0.2,
                   help="Anteil kuenstlicher Identity-Paare im Training "
                        "(0 = aus): Pitchfaktor 0, Ziel = Quelle")
    p.add_argument("--weighting", choices=("per-file", "none"), default="per-file",
                   help="Datei-Gewichtung: jede Datei zaehlt gleich viel")
    p.add_argument("--patience", type=int, default=100,
                   help="Epochen ohne Verbesserung bis Early Stopping")
    p.add_argument("--seed", type=int, default=1234,
                   help="Zufallsseed fuer torch und numpy")
    p.add_argument("--device", choices=("auto", "cpu", "cuda"), default="auto",
                   help="Rechengeraet")
    p.add_argument("--verbose", action="store_true",
                   help="zusaetzliche Hinweise (Geraet, Determinismus)")
    p.add_argument("--log-file", type=Path, default=None,
                   help="optional: zusaetzlich zeilengepuffert in diese Datei "
                        "schreiben (Default: nur stdout)")
    return p


class _Tee:
    """Schreibt jede Ausgabe in stdout UND in die Logdatei (zeilengepuffert)."""

    def __init__(self, stream, fp):
        self.stream = stream
        self.fp = fp

    def write(self, data):
        self.stream.write(data)
        self.fp.write(data)
        self.fp.flush()
        return len(data)

    def flush(self):
        self.stream.flush()
        self.fp.flush()


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.log_file is not None:
        args.log_file.parent.mkdir(parents=True, exist_ok=True)
        _fp = args.log_file.open("w", encoding="utf-8", buffering=1)
        sys.stdout = _Tee(sys.stdout, _fp)
        atexit.register(_fp.close)
    if args.epochs < 1:
        print("Fehler: --epochs muss >= 1 sein", flush=True)
        return 2
    if not args.hidden_sizes or any(h < 1 for h in args.hidden_sizes):
        print("Fehler: --hidden-sizes braucht Werte >= 1", flush=True)
        return 2
    if not args.pairs_dir.is_dir():
        print(f"Fehler: --pairs-dir nicht gefunden: {args.pairs_dir}", flush=True)
        return 2

    rates = RATES if args.rate == "all" else (int(args.rate),)
    results = []
    t0 = time.perf_counter()
    for rate in rates:
        try:
            results.append(train_rate(rate, args))
        except (FileNotFoundError, RuntimeError) as exc:
            print(f"Fehler: {exc}", flush=True)
            return 1
    print(f"Gesamtlaufzeit: {time.perf_counter() - t0:.1f} s", flush=True)

    ok = all(r["export_pruefung"]["bestanden"] for r in results)
    if not ok:
        print("FEHLER: Export-Rueckpruefung ueberschreitet die Toleranz.",
              flush=True)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
