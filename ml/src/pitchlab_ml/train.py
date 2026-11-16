"""Training des neuronalen Formant-Mappings fuer WP-75.

Liest den Paar-Index aus ``prepare.py`` (``frames_<rate>.npz``,
``pairs_<rate>.npz``, ``stats_<rate>.json``), trainiert je Abtastrate ein
kleines MLP und schreibt ein selbstbeschreibendes JSON-Modell, das der C-Kern
spaeter ohne Fremdbibliothek lesen kann.

Grundsaetze:
  * Raten werden nie gemischt; jede Rate bekommt ein eigenes Modell.
  * Das Netz sagt die *Differenz* der normierten Koeffizienten voraus
    (``z_ziel = z_quelle + netz(x)``); "nichts aendern" ist damit der
    natuerliche Startpunkt.
  * Neben dem MSE werden ein Nullinien-Referenzwert und ein hoerbares Mass
    (dB-Fehler der Spektralhuellkurve) ausgewiesen.

Aufruf::

    uv run pitchlab-train --rate 48000
    uv run pitchlab-train --rate all --epochs 1500 --verbose
"""

from __future__ import annotations

import argparse
import json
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

N_COEF = 12          # Koeffizienten k1..k12 (Reflexionskoeffizienten)
N_FEATURES = 13      # 12 Quell-Koeffizienten + 1 Pitch-Faktor
HIDDEN = 32          # Neuronen je versteckter Schicht
N_LAYERS = 3         # versteckte Schichten

ENV_N_FREQS = 40     # Frequenzstutzstellen fuer den dB-Huellenfehler
ENV_F_MIN_HZ = 100.0
ENV_F_NYQ_FRACTION = 0.45   # obere Stutzstelle als Anteil der Abtastrate

VAL_BATCH = 8192     # Validierung darf gross rechnen (kein Gradient)

_EPS = 1e-12


# --------------------------------------------------------------------------- #
# Hilfsfunktionen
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
    chunk: int = 4096,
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
    out = np.empty((n, len(freqs_hz)), dtype=np.float64)
    unstable = 0
    for start in range(0, n, chunk):
        block = k_coef[start:start + chunk].astype(np.float64)
        unstable += int((np.abs(block) >= 1.0).any(axis=1).sum())
        a = _reflection_to_direct(block)       # (m, order+1)
        a_sum = e @ a[:, 1:].T                 # (F, m)
        a_full = 1.0 - a_sum                   # A(e^jw)
        mag = np.maximum(np.abs(a_full), _EPS)
        db = -20.0 * np.log10(mag)             # (F, m)
        out[start:start + chunk] = db.T
    return out, unstable


def _envelope_error_db(
    k_target: np.ndarray,
    k_predict: np.ndarray,
    rate: int,
) -> dict:
    """Mittlerer Betragsfehler in dB zwischen Ziel- und Vorhersage-Huelle."""
    freqs = np.geomspace(ENV_F_MIN_HZ, ENV_F_NYQ_FRACTION * rate, ENV_N_FREQS)
    db_t, uns_t = _envelope_db(k_target, freqs, rate)
    db_p, uns_p = _envelope_db(k_predict, freqs, rate)
    db_t = np.clip(db_t, -200.0, 200.0)
    db_p = np.clip(db_p, -200.0, 200.0)
    diff = np.abs(db_p - db_t)
    return {
        "mittel_db": float(diff.mean()),
        "median_db": float(np.median(diff)),
        "n_instabil_ziel": int(uns_t),
        "n_instabil_vorhersage": int(uns_p),
        "n_frames": int(k_target.shape[0]),
        "n_freqs": int(ENV_N_FREQS),
        "freq_min_hz": float(freqs[0]),
        "freq_max_hz": float(freqs[-1]),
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
# Modell
# --------------------------------------------------------------------------- #

class FormantMLP(nn.Module):
    """13 -> 32 -> 32 -> 32 -> 12, tanh versteckt, lineare Ausgabe (Differenz)."""

    def __init__(self, n_in: int = N_FEATURES, hidden: int = HIDDEN,
                 n_out: int = N_COEF) -> None:
        super().__init__()
        self.fc1 = nn.Linear(n_in, hidden)
        self.fc2 = nn.Linear(hidden, hidden)
        self.fc3 = nn.Linear(hidden, hidden)
        self.out = nn.Linear(hidden, n_out)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        h = torch.tanh(self.fc1(x))
        h = torch.tanh(self.fc2(h))
        h = torch.tanh(self.fc3(h))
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
    if stats_path.is_file():
        stats = json.loads(stats_path.read_text(encoding="utf-8"))
        coef = stats.get("koeffizienten", {})
        mean = np.asarray(coef.get("mittelwert", []), dtype=np.float32)
        std = np.asarray(coef.get("streuung", []), dtype=np.float32)
    else:
        mean = np.empty(0, dtype=np.float32)
        std = np.empty(0, dtype=np.float32)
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
    z_src = (k[src] - mean) / std
    z_tgt = (k[tgt] - mean) / std
    f0_src = np.maximum(f0[src], 1e-3)
    f0_tgt = np.maximum(f0[tgt], 1e-3)
    pitch = np.log2(f0_tgt / f0_src).astype(np.float32)
    x = np.concatenate([z_src, pitch[:, None]], axis=1).astype(np.float32)
    dz = (z_tgt - z_src).astype(np.float32)

    return {
        "x": x, "z_src": z_src.astype(np.float32),
        "z_tgt": z_tgt.astype(np.float32), "dz": dz,
        "split": split, "path_id": path_id, "src": src,
        "mean": mean, "std": std,
        "n_frames": int(k.shape[0]),
    }


# --------------------------------------------------------------------------- #
# Export und Rueckpruefung
# --------------------------------------------------------------------------- #

def _export_model(model: FormantMLP, data: dict, rate: int,
                  metrics: dict, path: Path) -> dict:
    """Modell als selbstbeschreibendes JSON ablegen (RTNeural-Anordnung)."""
    sd = {name: tensor.detach().cpu().numpy()
          for name, tensor in model.state_dict().items()}
    layers: list[dict] = []
    for name, has_tanh in (("fc1", True), ("fc2", True),
                           ("fc3", True), ("out", False)):
        weights = sd[f"{name}.weight"].astype(np.float64)   # torch: [aus][ein]
        bias = sd[f"{name}.bias"].astype(np.float64)
        layers.append({
            "name": name,
            "type": "dense",
            # [eingang][ausgang]: Zeile i enthaelt die Gewichte des
            # Eingangsneurons i zu allen Ausgangsneuronen. Entspricht der
            # RTNeural-Konvention und erlaubt spaeteren Tausch.
            "layout": "[eingang][ausgang]",
            "weights": weights.T.tolist(),
            "bias": bias.tolist(),
        })
        if has_tanh:
            layers.append({"name": f"{name}_tanh", "type": "tanh"})

    k_mean = data["mean"].astype(float).tolist()
    k_std = data["std"].astype(float).tolist()
    export = {
        "format": "pitchlab-formant-mlp",
        "version": 1,
        "rate": int(rate),
        "in_shape": [N_FEATURES],
        "out_shape": [N_COEF],
        "layer_layout": "[eingang][ausgang]",
        "skip_connection": "z_ziel = z_quelle + netz(x)",
        "hidden_activation": "tanh",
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
        "metrics": metrics,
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
    dz = data["dz"]
    split = data["split"]
    src = data["src"]

    train_mask = split == 0
    val_mask = split == 1
    if not train_mask.any() or not val_mask.any():
        raise RuntimeError(
            f"[{rate}] Split leer (Training {int(train_mask.sum())}, "
            f"Validierung {int(val_mask.sum())}) - nichts zu trainieren."
        )

    x_tr, dz_tr = x[train_mask], dz[train_mask]
    src_tr = src[train_mask]
    x_val, dz_val = x[val_mask], dz[val_mask]
    z_src_val = data["z_src"][val_mask]

    # Identity-Paare: Quell-Frame gegen sich selbst (Pitchfaktor 0, Delta 0).
    # Ohne sie lernt das Netz nie, dass Gleichstand "nichts tun" bedeutet.
    n_identity = 0
    if args.identity_fraction > 0.0:
        n_identity = int(round(args.identity_fraction * x_tr.shape[0]))
    if n_identity > 0:
        pick_rng = np.random.default_rng(args.seed)
        pick = pick_rng.integers(0, x_tr.shape[0], size=n_identity)
        xi = x_tr[pick].copy()
        xi[:, -1] = 0.0
        x_tr = np.concatenate([x_tr, xi], axis=0)
        dz_tr = np.concatenate(
            [dz_tr, np.zeros((n_identity, N_COEF), dtype=np.float32)], axis=0)
        src_tr = np.concatenate([src_tr, src_tr[pick]])
    w_tr = _pair_weights(data["path_id"], src_tr, args.weighting)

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

    x_tr_t = torch.from_numpy(x_tr).to(device)
    dz_tr_t = torch.from_numpy(dz_tr).to(device)
    w_tr_t = torch.from_numpy(w_tr).to(device)
    x_val_t = torch.from_numpy(x_val).to(device)
    dz_val_t = torch.from_numpy(dz_val).to(device)

    # Nullinie: Netz liefert 0, Vorhersage ist die Quelle selbst.
    with torch.no_grad():
        err0 = dz_val_t
        null_mse = float((err0 * err0).mean())
        null_k1 = float((err0[:, 0] ** 2).mean())
        null_loss = null_mse + args.k1_penalty * null_k1

    model = FormantMLP().to(device)
    n_params = int(sum(p.numel() for p in model.parameters()))
    opt = torch.optim.Adam(model.parameters(), lr=args.lr,
                           weight_decay=args.weight_decay)
    gen = torch.Generator(device="cpu")
    gen.manual_seed(args.seed)

    print(f"[{rate}] {int(x_tr.shape[0])} Training "
          f"({int(train_mask.sum())} echt + {n_identity} Identity) / "
          f"{int(val_mask.sum())} Validierung, {n_params} Parameter, "
          f"k1-Penalty {args.k1_penalty}, weight-decay {args.weight_decay}, "
          f"Nullinie MSE {null_mse:.5f} (Verlust {null_loss:.5f})",
          flush=True)

    best = {"val_loss": float("inf"), "val_mse": float("inf"),
            "epoch": 0, "state": None}
    patience = 0
    history: list[dict] = []
    epochs_run = 0
    batch = args.batch_size
    n_train = x_tr.shape[0]

    for epoch in range(1, args.epochs + 1):
        epochs_run = epoch
        model.train()
        perm = torch.randperm(n_train, generator=gen).to(device)
        # Einmal mischen, dann zusammenhaengend slicen: gleiche Reihenfolge,
        # aber ohne Index-Kopie je Batch. Verlust bleibt auf dem Geraet und
        # wird nur einmal je Epoche nach Python geholt (kein Sync je Batch).
        xp = x_tr_t[perm]
        dp = dz_tr_t[perm]
        wp = w_tr_t[perm]
        total = torch.zeros((), device=device)
        for start in range(0, n_train, batch):
            xb = xp[start:start + batch]
            db = dp[start:start + batch]
            wb = wp[start:start + batch]
            pred = model(xb)
            err = pred - db
            mse = ((err * err).mean(dim=1) * wb).sum() / wb.sum()
            k1 = ((pred[:, 0] ** 2) * wb).sum() / wb.sum()
            loss = mse + args.k1_penalty * k1
            opt.zero_grad(set_to_none=True)
            loss.backward()
            opt.step()
            total += loss.detach() * xb.shape[0]
        train_loss = float(total) / max(n_train, 1)

        model.eval()
        with torch.no_grad():
            parts = [model(x_val_t[s:s + VAL_BATCH])
                     for s in range(0, x_val.shape[0], VAL_BATCH)]
            pred_val = torch.cat(parts)
            err = pred_val - dz_val_t
            val_mse = float((err * err).mean())
            val_k1 = float((pred_val[:, 0] ** 2).mean())
            val_loss = val_mse + args.k1_penalty * val_k1
            mean_abs_k1 = float(err[:, 0].abs().mean())
            mean_abs_all = float(err.abs().mean())

        history.append({
            "epoche": epoch,
            "train_loss": round(train_loss, 6),
            "val_loss": round(val_loss, 6),
            "val_mse": round(val_mse, 6),
            "mean_abs_k1": round(mean_abs_k1, 6),
            "mean_abs_alle": round(mean_abs_all, 6),
        })
        print(f"[{rate}] Epoche {epoch:4d} | train {train_loss:.5f} | "
              f"val {val_loss:.5f} (Null {null_loss:.5f}) | "
              f"|k1| {mean_abs_k1:.5f} | alle {mean_abs_all:.5f}",
              flush=True)

        if val_loss < best["val_loss"] - 1e-9:
            best = {
                "val_loss": val_loss,
                "val_mse": val_mse,
                "epoch": epoch,
                "state": {name: tensor.detach().clone()
                          for name, tensor in model.state_dict().items()},
            }
            patience = 0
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
        parts = [model(x_val_t[s:s + VAL_BATCH])
                 for s in range(0, x_val.shape[0], VAL_BATCH)]
        pred_best = torch.cat(parts)
        err = pred_best - dz_val_t
        best_val_mse = float((err * err).mean())
        best_val_k1 = float((pred_best[:, 0] ** 2).mean())
        best_val_loss = best_val_mse + args.k1_penalty * best_val_k1
        mean_abs_k1 = float(err[:, 0].abs().mean())
        mean_abs_all = float(err.abs().mean())
        # Pitchfaktor 0: Vorhersage muss nahe der Quelle liegen.
        x_pitch0 = x_val_t.clone()
        x_pitch0[:, -1] = 0.0
        pred0 = torch.cat([model(x_pitch0[s:s + VAL_BATCH])
                           for s in range(0, x_val.shape[0], VAL_BATCH)])
        pitch0_delta = float(pred0.abs().mean())

    # Hoerbares Mass: dB-Fehler der Spektralhuellkurve.
    std = data["std"].astype(np.float64)
    mean = data["mean"].astype(np.float64)
    k_tgt_val = data["z_tgt"][val_mask].astype(np.float64) * std + mean
    pred_np = pred_best.cpu().numpy().astype(np.float64)
    z_src_val_np = z_src_val.astype(np.float64)
    k_pred_val = (z_src_val_np + pred_np) * std + mean
    k_null_val = z_src_val_np * std + mean
    env_model = _envelope_error_db(k_tgt_val, k_pred_val, rate)
    env_null = _envelope_error_db(k_tgt_val, k_null_val, rate)

    improvement_pct = (1.0 - best_val_mse / null_mse) * 100.0 if null_mse > 0 else 0.0
    improvement_loss_pct = (1.0 - best_val_loss / null_loss) * 100.0 if null_loss > 0 else 0.0

    runtime = time.perf_counter() - t_start
    metrics = {
        "rate": rate,
        "epochen_gelaufen": epochs_run,
        "beste_epoche": best["epoch"],
        "epochen_limit": args.epochs,
        "patience": args.patience,
        "parameter": n_params,
        "lr": args.lr,
        "batch_size": args.batch_size,
        "k1_penalty": args.k1_penalty,
        "weight_decay": args.weight_decay,
        "weighting": args.weighting,
        "identity_fraction": args.identity_fraction,
        "seed": args.seed,
        "device": str(device),
        "paare": {
            "training": int(x_tr.shape[0]),
            "training_echt": int(train_mask.sum()),
            "training_identity": int(n_identity),
            "validierung": int(val_mask.sum()),
        },
        "validierung": {
            "mse": best_val_mse,
            "k1_term": best_val_k1,
            "loss": best_val_loss,
            "mean_abs_k1": mean_abs_k1,
            "mean_abs_alle": mean_abs_all,
        },
        "nullinie": {
            "mse": null_mse,
            "k1_term": null_k1,
            "loss": null_loss,
        },
        "verbesserung_prozent_mse": improvement_pct,
        "verbesserung_prozent_loss": improvement_loss_pct,
        "huellenfehler_db": {
            "modell": env_model,
            "nullinie": env_null,
        },
        "pitch_null_test": {
            "mean_abs_delta": pitch0_delta,
            "hinweis": ("Mittlerer Betrag der Netzausgabe bei Pitchfaktor 0; "
                        "nahe 0 heisst: Vorhersage liegt nahe der Quelle."),
        },
        "laufzeit_s": round(runtime, 1),
        "history": history,
    }

    # Export
    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    model_path = out_dir / f"formant_model_{rate}.json"
    meta_path = out_dir / f"formant_model_{rate}.meta.json"
    export = _export_model(model, data, rate, metrics, model_path)
    verify = _verify_export(model, export, x_val)
    metrics["export_pruefung"] = verify

    # Export erneut laden, damit die Rueckpruefung wirklich die Datei testet.
    with model_path.open("r", encoding="utf-8") as fh:
        reloaded = json.load(fh)
    verify2 = _verify_export(model, reloaded, x_val)
    metrics["export_pruefung"] = verify2
    with model_path.open("w", encoding="utf-8") as fh:
        json.dump(export, fh, ensure_ascii=False, indent=1)
    with meta_path.open("w", encoding="utf-8") as fh:
        json.dump(metrics, fh, ensure_ascii=False, indent=1)

    print(f"[{rate}] fertig: val MSE {best_val_mse:.5f} vs Null {null_mse:.5f} "
          f"({improvement_pct:+.1f} %), Huellenfehler "
          f"{env_model['mittel_db']:.2f} dB vs {env_null['mittel_db']:.2f} dB, "
          f"Export max diff {verify2['max_abs_diff']:.2e}, "
          f"{runtime:.1f} s", flush=True)
    print(f"[{rate}] Modell: {model_path} ({model_path.stat().st_size} B), "
          f"Meta: {meta_path} ({meta_path.stat().st_size} B)", flush=True)

    return metrics


# --------------------------------------------------------------------------- #
# CLI
# --------------------------------------------------------------------------- #

def build_parser() -> argparse.ArgumentParser:
    root = _repo_root()
    p = argparse.ArgumentParser(
        prog="pitchlab-train",
        description=(
            "Trainiert je Abtastrate ein kleines MLP, das die normierten "
            "Formant-Koeffizienten verschiebt (Differenz zur Quelle). "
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
    p.add_argument("--k1-penalty", type=float, default=10.0,
                   help="Gewicht des Energie-Terms (Delta z1)^2; hoch haelt "
                        "den ersten Koeffizienten bei der Quelle")
    p.add_argument("--identity-fraction", type=float, default=0.2,
                   help="Anteil kuenstlicher Identity-Paare im Training "
                        "(0 = aus): Pitchfaktor 0, Delta 0")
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
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.epochs < 1:
        print("Fehler: --epochs muss >= 1 sein", flush=True)
        return 2
    if args.pairs_dir.is_dir() is False:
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
