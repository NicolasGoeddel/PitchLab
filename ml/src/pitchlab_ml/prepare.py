"""Vorbereitung des Paar-Index fuer WP-75 (Neuronales Formant-Mapping).

Liest die Merkmals-CSVs des C-Extraktors (``tools/pl_dataset_gen.c``, Format
v0.4), filtert unbrauchbare Frames, gruppiert sie je Datei und bildet
Quell-/Ziel-Paare *innerhalb derselben Datei*: ein zufaelliger Quell-Frame aus
der ganzen Datei gegen einen zufaelligen Ziel-Frame derselben Datei. Damit ist
das gesamte Tonhoehen-Kontinuum vertreten (kleine, mittlere und grosse
Spruenge), nicht nur die beiden Rand-Fuenftel.

Grundsaetze (bewusst festgeschrieben):
  * Abtastraten werden niemals gemischt.
  * Der Zug-/Validierungs-Split laeuft nach *Saenger*, nie nach Datei.
  * Bei der Paarung gibt es *keine* Zeitabstands-Bedingung: der Vokal ist
    innerhalb einer Datei konstant, der zeitliche Abstand traegt keine
    Information.

Das Skript ist rein vorbereitend: kein Training, kein Modell, kein Export.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
import time
import zlib
from pathlib import Path

import numpy as np
import pandas as pd

# --------------------------------------------------------------------------- #
# Konstanten
# --------------------------------------------------------------------------- #

RATES = (44100, 48000, 96000)
RATE_CHOICES = (*[str(r) for r in RATES], "all")

# WP-75: Der C-Kern liefert seit dem Lag-Window-Wegfall scharfe 64-Ordnung-
# Formanten; das Netz bekommt den vollen Vektor (vorher k1..k12).
N_K = 64
FEATURE_COLS = [f"k{i}" for i in range(1, N_K + 1)]
READ_COLS = ["datei", "pos", "f0", "conf", "rms", *FEATURE_COLS, "status"]
CHUNK_ROWS = 400_000

_SINGER_RE = re.compile(r"^(?:male|female)\d+$")

# Zaehlschluessel, die im stats-JSON immer vorhanden sein sollen.
_EMPTY_COUNTERS = {
    "zeilen_gesamt": 0,
    "zeilen_ausserhalb_plan": 0,
    "verworfen_status": 0,
    "verworfen_f0_zu_tief": 0,
    "verworfen_f0_zu_hoch": 0,
    "verworfen_koeffizient_nan": 0,
    "frames_behalten": 0,
    "dateien_im_plan": 0,
    "dateien_gelesen": 0,
    "dateien_excerpts": 0,
    "dateien_dublette": 0,
    "dateien_spanne_zu_klein": 0,
    "dateien_ohne_frames": 0,
    "paare_verworfen_intervall": 0,
    "paare_verworfen_limit": 0,
    # Referenzzaehler fuer den getrennten Effekt beider Schwellen (alt=2 neu=7).
    "dateien_spanne_unter_2": 0,
    "dateien_spanne_unter_7": 0,
    "paare_intervall_unter_2": 0,
    "paare_intervall_unter_7": 0,
    "paare_behalten": 0,
    "paare_training": 0,
    "paare_validierung": 0,
}


# --------------------------------------------------------------------------- #
# Hilfsfunktionen
# --------------------------------------------------------------------------- #

def _repo_root() -> Path:
    """Projektwurzel: ml/src/pitchlab_ml/prepare.py -> parents[3]."""
    return Path(__file__).resolve().parents[3]


def _split_semitones(f0: np.ndarray) -> float:
    """Tonhoehenspanne einer Datei in Halbtoenen."""
    lo = float(np.min(f0))
    hi = float(np.max(f0))
    if lo <= 0.0 or hi <= 0.0:
        return 0.0
    return 12.0 * math.log2(hi / lo)


def _interval_semitones(f0_a: np.ndarray, f0_b: np.ndarray) -> np.ndarray:
    """Halbton-Abstand zweier F0-Arrays, betragsmaessig."""
    return 12.0 * np.abs(np.log2(f0_b / f0_a))


def _parse_meta(path: str) -> dict:
    """Saenger, Stil und Technik aus dem vollstaendigen Pfad ableiten."""
    parts = Path(path).parts
    dirs = parts[:-1] if parts else ()
    singer = style = technique = None
    for idx, part in enumerate(dirs):
        if _SINGER_RE.match(part):
            singer = part
            if idx + 1 < len(dirs):
                style = dirs[idx + 1]
            if idx + 2 < len(dirs):
                technique = dirs[idx + 2]
            break
    return {"pfad": path, "sänger": singer, "technik": technique, "stil": style}


def _is_excerpt(path: str) -> bool:
    parts = Path(path).parts[:-1]
    return any(p == "excerpts" for p in parts)


def _stable_seed(seed: int, path: str, stream: int) -> np.ndarray:
    """Deterministischer, reihenfolgeunabhaengiger Seed je Datei/Strom."""
    crc = zlib.crc32(path.encode("utf-8")) & 0xFFFFFFFF
    return np.array([seed, crc, stream], dtype=np.uint64)


# --------------------------------------------------------------------------- #
# Dateiplan: Dateiliste einlesen, Excerpts/Dubletten aussortieren, --limit
# --------------------------------------------------------------------------- #

def _read_paths(csv_path: Path, list_path: Path) -> list[str]:
    """Dateiliste bevorzugt aus list_<rate>.txt, sonst aus der CSV."""
    if list_path.is_file():
        with list_path.open("r", encoding="utf-8") as fh:
            paths = [line.strip() for line in fh if line.strip()]
        if paths:
            return paths
    paths: list[str] = []
    seen: set[str] = set()
    for chunk in pd.read_csv(
        csv_path, comment="#", usecols=["datei"], chunksize=CHUNK_ROWS,
        dtype={"datei": "string"}, keep_default_na=False,
    ):
        for path in chunk["datei"].tolist():
            if path not in seen:
                seen.add(path)
                paths.append(path)
    return paths


def _build_plan(paths: list[str], counters: dict, log) -> tuple[list[str], dict]:
    """Dubletten und Excerpts entfernen; alphabetisch stabile Reihenfolge."""
    unique = sorted(set(paths))

    # Dubletten: gleicher Dateiname unter verschiedenen Saengern.
    # Vor der Excerpt-Ausfilterung, damit auch Dubletten in excerpts gemeldet
    # werden (erwartet: genau ein Treffer, m9_caro_vibrato.wav).
    by_name: dict[str, list[str]] = {}
    for path in unique:
        by_name.setdefault(Path(path).name, []).append(path)
    dropped: set[str] = set()
    dup_report: list[dict] = []
    for name, group in sorted(by_name.items()):
        if len(group) > 1:
            ordered = sorted(group)
            for path in ordered[1:]:
                dropped.add(path)
                counters["dateien_dublette"] += 1
                dup_report.append({"behalten": ordered[0], "verworfen": path})
                print(f"Dublette: {name} -> behalte {ordered[0]}, "
                      f"verwerfe {path}", file=sys.stderr)
    kept = [p for p in unique if p not in dropped]

    # Excerpts: Dateien ohne konstanten Vokal.
    plan: list[str] = []
    for path in kept:
        if _is_excerpt(path):
            counters["dateien_excerpts"] += 1
            log(f"  ausschliessen (excerpts): {path}")
        else:
            plan.append(path)
    return plan, {"dubletten": dup_report}


def _singer_split(plan: list[str], seed: int, fraction: float) -> tuple[set[str], list[str]]:
    """Saengerliste mischen und Validierungsanteil abtrennen."""
    singers = sorted({m["sänger"] for m in map(_parse_meta, plan) if m["sänger"]})
    if not singers:
        return set(), []
    rng = np.random.default_rng(seed)
    order = list(rng.permutation(len(singers)))
    shuffled = [singers[i] for i in order]
    n_val = int(round(fraction * len(shuffled)))
    if fraction > 0.0:
        n_val = max(1, n_val)
    n_val = min(n_val, len(shuffled))
    return set(shuffled[:n_val]), singers


# --------------------------------------------------------------------------- #
# CSV-Streaming
# --------------------------------------------------------------------------- #

def _iter_files(csv_path: Path, counters: dict):
    """CSV blockweise lesen und je Datei ein DataFrame liefern.

    Die CSV ist dateiweise zusammenhaengend; ein Blockende kann eine Datei
    zerteilen. Deshalb wird die jeweils letzte Dateigruppe eines Blocks
    zurueckgehalten und mit dem naechsten Block verschmolzen.
    """
    reader = pd.read_csv(
        csv_path,
        comment="#",
        usecols=READ_COLS,
        chunksize=CHUNK_ROWS,
        dtype={
            "datei": "string",
            "pos": "int64",
            "f0": "float32",
            "conf": "float32",
            "rms": "float32",
            **{c: "float32" for c in FEATURE_COLS},
            "status": "string",
        },
    )
    pending: pd.DataFrame | None = None
    pending_path: str | None = None
    for chunk in reader:
        counters["zeilen_gesamt"] += len(chunk)
        if pending is not None:
            chunk = pd.concat([pending, chunk], ignore_index=True)
        last = str(chunk["datei"].iloc[-1])
        mask = (chunk["datei"] == last).to_numpy()
        pending = chunk.loc[mask].reset_index(drop=True)
        pending_path = last
        body = chunk.loc[~mask]
        for path, group in body.groupby("datei", sort=False):
            yield str(path), group.reset_index(drop=True)
    if pending is not None and len(pending):
        yield str(pending_path), pending


# --------------------------------------------------------------------------- #
# Verarbeitung einer Rate
# --------------------------------------------------------------------------- #

def _process_file(
    path: str,
    df: pd.DataFrame,
    rate: int,
    args: argparse.Namespace,
    counters: dict,
    status_counts: dict,
    per_file_val_frac: float = 0.0,
) -> dict | None:
    """Frames einer Datei filtern und Paare bilden.

    Rueckgabe ``None``, wenn die Datei ausgeschlossen wird; sonst ein Dict mit
    ``k``, ``f0``, ``t``, ``conf``, ``rms``, ``src``, ``tgt`` (Datei-lokale
    Indizes) sowie der Bandgroesse.
    """
    status = df["status"].to_numpy(dtype=object)
    ok = status == "ok"
    if not ok.all():
        bad = status[~ok]
        for name, cnt in pd.Series(bad).value_counts().items():
            status_counts[str(name)] = status_counts.get(str(name), 0) + int(cnt)
        counters["verworfen_status"] += int((~ok).sum())

    f0 = df["f0"].to_numpy(dtype=np.float32)[ok]
    pos = df["pos"].to_numpy(dtype=np.int64)[ok]
    conf = df["conf"].to_numpy(dtype=np.float32)[ok]
    rms = df["rms"].to_numpy(dtype=np.float32)[ok]
    k = df[FEATURE_COLS].to_numpy(dtype=np.float32)[ok]

    # F0-Bereich
    too_low = f0 < args.min_f0
    too_high = f0 > args.max_f0
    counters["verworfen_f0_zu_tief"] += int(too_low.sum())
    counters["verworfen_f0_zu_hoch"] += int(too_high.sum())
    keep = ~(too_low | too_high)

    # Unvollstaendige Koeffizienten trotz status=ok
    finite = np.isfinite(k).all(axis=1)
    counters["verworfen_koeffizient_nan"] += int((keep & ~finite).sum())
    keep &= finite

    if not keep.any():
        counters["dateien_ohne_frames"] += 1
        return None

    f0 = f0[keep]
    pos = pos[keep]
    conf = conf[keep]
    rms = rms[keep]
    k = k[keep]
    t = pos.astype(np.float64) / float(rate)

    # Spanne
    span = _split_semitones(f0)
    # Getrennter Beleg: wie viele Dateien jede der beiden Referenzschwellen
    # (alt 2, neu 7 Halbtoene) einzeln ausschliessen wuerde.
    if span < 2.0:
        counters["dateien_spanne_unter_2"] += 1
    if span < 7.0:
        counters["dateien_spanne_unter_7"] += 1
    if span < args.min_span_semitones:
        counters["dateien_spanne_zu_klein"] += 1
        return None

    # Kontinuums-Paarung ohne Zeit- und ohne Tonhoehen-Bedingung: Quelle und
    # Ziel sind zwei unabhaengige Zufallspermutationen *aller* Frames der
    # Datei. Jeder Frame ist damit einmal Quelle und einmal Ziel; kleine,
    # mittlere und grosse Intervalle kommen gleichmaessig vor.
    f0_64 = f0.astype(np.float64)
    n_all = len(f0_64)
    rng_src = np.random.default_rng(_stable_seed(args.seed, path, 0))
    rng_tgt = np.random.default_rng(_stable_seed(args.seed, path, 1))

    if per_file_val_frac > 0.0 and n_all >= 4:
        # Einzel-Saenger-Ordner: leakfreier Zeitblock-Split je Datei
        # (erste 1-frac = Training, letzte frac = Validierung, strikt getrennt).
        cut = int(round(n_all * (1.0 - per_file_val_frac)))
        cut = max(2, min(n_all - 2, cut))
        src_tr = rng_src.permutation(cut)
        tgt_tr = rng_tgt.permutation(cut)
        src_va = rng_src.permutation(n_all - cut) + cut
        tgt_va = rng_tgt.permutation(n_all - cut) + cut
        src = np.concatenate([src_tr, src_va])
        tgt = np.concatenate([tgt_tr, tgt_va])
        psplit = np.concatenate([
            np.zeros(len(src_tr), dtype=np.int8),
            np.ones(len(src_va), dtype=np.int8),
        ])
        fsplit_local = np.zeros(n_all, dtype=np.int8)
        fsplit_local[cut:] = 1
    else:
        src = rng_src.permutation(n_all)
        tgt = rng_tgt.permutation(n_all)
        psplit = None
        fsplit_local = None

    # Sicherheitspruefung: Mindestabstand der Tonhoehen.
    interval = _interval_semitones(f0_64[src], f0_64[tgt])
    # Getrennter Beleg: wie viele Paare jede Referenzschwelle einzeln entfernt.
    counters["paare_intervall_unter_2"] += int((interval < 2.0).sum())
    counters["paare_intervall_unter_7"] += int((interval < 7.0).sum())
    valid = interval >= args.min_interval_semitones
    counters["paare_verworfen_intervall"] += int((~valid).sum())
    src = src[valid]
    tgt = tgt[valid]
    if psplit is not None:
        psplit = psplit[valid]

    # Lange Dateien begrenzen, damit sie nicht dominieren.
    if args.max_pairs_per_file > 0 and len(src) > args.max_pairs_per_file:
        counters["paare_verworfen_limit"] += len(src) - args.max_pairs_per_file
        if psplit is not None:
            tr_idx = np.flatnonzero(psplit == 0)
            va_idx = np.flatnonzero(psplit == 1)
            max_va = max(1, int(round(args.max_pairs_per_file * per_file_val_frac)))
            max_tr = max(1, args.max_pairs_per_file - max_va)
            keep_idx = np.concatenate([tr_idx[:max_tr], va_idx[:max_va]])
            src = src[keep_idx]
            tgt = tgt[keep_idx]
            psplit = psplit[keep_idx]
        else:
            src = src[: args.max_pairs_per_file]
            tgt = tgt[: args.max_pairs_per_file]

    return {
        "k": k,
        "f0": f0,
        "t": t.astype(np.float32),
        "conf": conf,
        "rms": rms,
        "src": src.astype(np.int64),
        "tgt": tgt.astype(np.int64),
        "psplit": psplit,
        "fsplit": fsplit_local,
    }


def _hash_index(arrays: dict[str, np.ndarray]) -> str:
    """Pruefsumme ueber die Array-Inhalte (Determinismus-Beleg)."""
    h = hashlib.sha256()
    for key in sorted(arrays):
        h.update(key.encode("ascii"))
        h.update(np.ascontiguousarray(arrays[key]).tobytes())
    return h.hexdigest()


def prepare_rate(rate: int, args: argparse.Namespace) -> dict:
    """Eine Abtastrate vollstaendig verarbeiten."""
    t_start = time.perf_counter()
    datasets_dir: Path = args.datasets_dir
    csv_path = datasets_dir / f"dataset_{rate}.csv"
    list_path = datasets_dir / f"list_{rate}.txt"
    if not csv_path.is_file():
        raise FileNotFoundError(f"CSV fehlt: {csv_path}")

    counters = dict(_EMPTY_COUNTERS)
    status_counts: dict[str, int] = {}
    log = print if args.verbose else (lambda *a, **k: None)

    print(f"[{rate}] Dateiliste einlesen ...", flush=True)
    all_paths = _read_paths(csv_path, list_path)
    print(f"[{rate}] {len(all_paths)} Dateien in der Liste", flush=True)

    plan, extra = _build_plan(all_paths, counters, log)

    if args.limit and args.limit > 0:
        plan = plan[: args.limit]
    counters["dateien_im_plan"] = len(plan)
    plan_set = set(plan)

    val_singers, all_singers = _singer_split(plan, args.seed, args.val_singer_fraction)
    per_file_val_frac = 0.0
    if len(all_singers) < 2 and args.val_singer_fraction > 0.0:
        per_file_val_frac = max(0.05, min(0.45, float(args.val_singer_fraction)))
        print(f"[{rate}] Kein Mehr-Saenger-Verzeichnis -> leakfreier "
              f"Zeitblock-Split je Datei ({per_file_val_frac * 100:.0f} % Validierung)",
              flush=True)
    else:
        print(f"[{rate}] Validierungs-Saenger: {sorted(val_singers)}", flush=True)

    meta = {p: _parse_meta(p) for p in plan}
    path_ids = {p: i for i, p in enumerate(plan)}

    frame_parts: list[dict] = []
    pair_src: list[np.ndarray] = []
    pair_tgt: list[np.ndarray] = []
    pair_split: list[np.ndarray] = []
    frame_split: list[np.ndarray] = []
    offset = 0

    processed = 0
    total = len(plan)
    for path, df in _iter_files(csv_path, counters):
        if path not in plan_set:
            counters["zeilen_ausserhalb_plan"] += len(df)
            continue
        if processed >= total:  # alle Plan-Dateien gesehen (z. B. --limit)
            break
        res = _process_file(path, df, rate, args, counters, status_counts,
                            per_file_val_frac=per_file_val_frac)
        pid = path_ids[path]
        switch = 1 if meta[path]["sänger"] in val_singers else 0

        if res is None:
            frame_parts.append({
                "k": np.empty((0, N_K), dtype=np.float32),
                "f0": np.empty(0, dtype=np.float32),
                "t": np.empty(0, dtype=np.float32),
                "conf": np.empty(0, dtype=np.float32),
                "rms": np.empty(0, dtype=np.float32),
                "pid": np.empty(0, dtype=np.int32),
            })
            processed += 1
            continue

        n = len(res["f0"])
        counters["frames_behalten"] += n
        frame_parts.append({
            "k": res["k"],
            "f0": res["f0"],
            "t": res["t"],
            "conf": res["conf"],
            "rms": res["rms"],
            "pid": np.full(n, pid, dtype=np.int32),
        })
        if res["fsplit"] is not None:
            frame_split.append(res["fsplit"])
        else:
            frame_split.append(np.full(n, switch, dtype=np.int8))

        if len(res["src"]):
            pair_src.append(res["src"] + offset)
            pair_tgt.append(res["tgt"] + offset)
            if res["psplit"] is not None:
                ps = res["psplit"]
                pair_split.append(ps)
                n_val_p = int((ps == 1).sum())
                n_tr_p = len(ps) - n_val_p
                counters["paare_validierung"] += n_val_p
                counters["paare_training"] += n_tr_p
            else:
                pair_split.append(np.full(len(res["src"]), switch, dtype=np.int8))
                if switch:
                    counters["paare_validierung"] += len(res["src"])
                else:
                    counters["paare_training"] += len(res["src"])
            counters["paare_behalten"] += len(res["src"])
        offset += n
        counters["dateien_gelesen"] += 1
        processed += 1
        if args.verbose:
            print(f"  [{processed}/{total}] {n:6d} Frames, "
                  f"{len(res['src']):5d} Paare  {Path(path).name}", flush=True)
        elif processed % 250 == 0 or processed == total:
            print(f"[{rate}] {processed}/{total} Dateien ...", flush=True)

    if not frame_parts:
        frames = {
            "k": np.empty((0, N_K), dtype=np.float32),
            "f0": np.empty(0, dtype=np.float32),
            "t": np.empty(0, dtype=np.float32),
            "conf": np.empty(0, dtype=np.float32),
            "rms": np.empty(0, dtype=np.float32),
            "path_id": np.empty(0, dtype=np.int32),
        }
    else:
        frames = {
            "k": np.concatenate([p["k"] for p in frame_parts], axis=0),
            "f0": np.concatenate([p["f0"] for p in frame_parts]),
            "t": np.concatenate([p["t"] for p in frame_parts]),
            "conf": np.concatenate([p["conf"] for p in frame_parts]),
            "rms": np.concatenate([p["rms"] for p in frame_parts]),
            "path_id": np.concatenate([p["pid"] for p in frame_parts]),
        }
    fsplit = (np.concatenate(frame_split) if frame_split
              else np.empty(0, dtype=np.int8))

    if pair_src:
        pairs = {
            "src": np.concatenate(pair_src),
            "tgt": np.concatenate(pair_tgt),
            "split": np.concatenate(pair_split),
        }
    else:
        pairs = {
            "src": np.empty(0, dtype=np.int32),
            "tgt": np.empty(0, dtype=np.int32),
            "split": np.empty(0, dtype=np.int8),
        }
    pairs["src"] = pairs["src"].astype(np.int32)
    pairs["tgt"] = pairs["tgt"].astype(np.int32)
    pairs["split"] = pairs["split"].astype(np.int8)

    # Normalisierung nur aus dem Trainingsanteil derselben Rate.
    train_mask = fsplit == 0
    if train_mask.any():
        k_train = frames["k"][train_mask].astype(np.float64)
        k_mean = k_train.mean(axis=0)
        k_std = k_train.std(axis=0)
    else:
        k_mean = np.zeros(N_K, dtype=np.float64)
        k_std = np.ones(N_K, dtype=np.float64)

    runtime = time.perf_counter() - t_start
    index_hash = _hash_index({**frames, **pairs})

    stats = {
        "rate": rate,
        "seed": args.seed,
        "parameter": {
            "min_f0": args.min_f0,
            "max_f0": args.max_f0,
            "min_span_semitones": args.min_span_semitones,
            "min_interval_semitones": args.min_interval_semitones,
            "max_pairs_per_file": args.max_pairs_per_file,
            "val_singer_fraction": args.val_singer_fraction,
            "limit": args.limit,
            "paarung": "zufall_gesamtkontinuum",
            "zeitbedingung_bei_paarung": False,
        },
        "zaehler": counters,
        "status_verworfen": status_counts,
        "dateien": {
            "gesamt_liste": len(all_paths),
            "im_plan": len(plan),
            "verarbeitet": counters["dateien_gelesen"],
            "excerpts_ausgeschlossen": counters["dateien_excerpts"],
            "dubletten_ausgeschlossen": counters["dateien_dublette"],
            "dubletten_details": extra["dubletten"],
        },
        "saenger": {
            "alle": sorted(all_singers),
            "validierung": sorted(val_singers),
            "training": sorted(set(all_singers) - val_singers),
        },
        "frames": int(frames["f0"].shape[0]),
        "f0_bereich_hz": (
            [float(frames["f0"].min()), float(frames["f0"].max())]
            if frames["f0"].size else [None, None]
        ),
        "paare": {
            "gesamt": int(pairs["src"].shape[0]),
            "training": int((pairs["split"] == 0).sum()),
            "validierung": int((pairs["split"] == 1).sum()),
        },
        "schwellen_vergleich": {
            "hinweis": ("Referenzschwellen 2 (alt) und 7 (neu) Halbtoene, "
                        "jeweils einzeln gezaehlt"),
            "dateien_spanne_unter_2": counters["dateien_spanne_unter_2"],
            "dateien_spanne_unter_7": counters["dateien_spanne_unter_7"],
            "paare_intervall_unter_2": counters["paare_intervall_unter_2"],
            "paare_intervall_unter_7": counters["paare_intervall_unter_7"],
        },
        "koeffizienten": {
            "mittelwert": [float(v) for v in k_mean],
            "streuung": [float(v) for v in k_std],
            "nur_training": True,
        },
        "index_sha256": index_hash,
        "laufzeit_s": round(runtime, 2),
    }

    print(f"[{rate}] fertig: {stats['frames']} Frames, "
          f"{stats['paare']['gesamt']} Paare "
          f"(Training {stats['paare']['training']} / "
          f"Validierung {stats['paare']['validierung']}), "
          f"{runtime:.1f} s", flush=True)

    if not args.dry_run:
        out_dir: Path = args.out_dir
        out_dir.mkdir(parents=True, exist_ok=True)
        np.savez(out_dir / f"frames_{rate}.npz", **frames)
        np.savez(out_dir / f"pairs_{rate}.npz", **pairs)
        paths_json = {str(pid): meta[p] for p, pid in path_ids.items()}
        with (out_dir / f"paths_{rate}.json").open("w", encoding="utf-8") as fh:
            json.dump(paths_json, fh, ensure_ascii=False, indent=1)
        with (out_dir / f"stats_{rate}.json").open("w", encoding="utf-8") as fh:
            json.dump(stats, fh, ensure_ascii=False, indent=2)
        print(f"[{rate}] geschrieben nach {out_dir}", flush=True)
    else:
        print(f"[{rate}] --dry-run: nichts geschrieben", flush=True)

    return stats


# --------------------------------------------------------------------------- #
# CLI
# --------------------------------------------------------------------------- #

def build_parser() -> argparse.ArgumentParser:
    root = _repo_root()
    p = argparse.ArgumentParser(
        prog="pitchlab-prepare",
        description=(
            "Filtert die pitchlab-Merkmals-CSVs, gruppiert Frames je Datei und "
            "bildet Quell-/Ziel-Paare aus dem ganzen Tonhoehen-Kontinuum je "
            "Datei (zufaellige Quelle gegen zufaelliges Ziel, ohne Zeit- und "
            "ohne Tonhoehen-Bedingung). Raten werden nie gemischt."
        ),
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--rate", choices=RATE_CHOICES, default="all",
                   help="Abtastrate(n); 'all' verarbeitet 44100, 48000 und 96000")
    p.add_argument("--datasets-dir", type=Path,
                   default=root / "build-dg" / "datasets",
                   help="Verzeichnis mit dataset_<rate>.csv und list_<rate>.txt")
    p.add_argument("--out-dir", type=Path, default=root / "build-dg" / "pairs",
                   help="Zielverzeichnis fuer frames/pairs/paths/stats je Rate")
    p.add_argument("--min-f0", type=float, default=60.0,
                   help="untere F0-Grenze in Hz")
    p.add_argument("--max-f0", type=float, default=1100.0,
                   help="obere F0-Grenze in Hz")
    p.add_argument("--min-span-semitones", type=float, default=0.0,
                   help="Mindest-Tonhoehenspanne einer Datei in Halbtoenen "
                        "(0 = keine Bedingung)")
    p.add_argument("--min-interval-semitones", type=float, default=0.0,
                   help="Mindest-Tonhoehenabstand innerhalb eines Paares "
                        "(0 = keine Bedingung)")
    p.add_argument("--max-pairs-per-file", type=int, default=5000,
                   help="Paare je Datei begrenzen (0 = unbegrenzt)")
    p.add_argument("--val-singer-fraction", type=float, default=0.15,
                   help="Anteil der Saenger fuer Validierung (Split nach Saenger)")
    p.add_argument("--seed", type=int, default=1234,
                   help="Zufallsseed fuer Mischung und Saenger-Split")
    p.add_argument("--limit", type=int, default=0,
                   help="nur die ersten N Dateien (Schnelltest, 0 = alle)")
    p.add_argument("--overwrite", action="store_true",
                   help="vorhandene Ausgabedateien ueberschreiben")
    p.add_argument("--dry-run", action="store_true",
                   help="alles berechnen, aber nichts schreiben")
    p.add_argument("--verbose", action="store_true",
                   help="ausfuehrlicher Fortschritt je Datei")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if not (0.0 <= args.val_singer_fraction < 1.0):
        print("Fehler: --val-singer-fraction muss in [0, 1) liegen", file=sys.stderr)
        return 2
    if not args.datasets_dir.is_dir():
        print(f"Fehler: --datasets-dir nicht gefunden: {args.datasets_dir}",
              file=sys.stderr)
        return 2

    rates = RATES if args.rate == "all" else (int(args.rate),)
    if not args.dry_run:
        args.out_dir.mkdir(parents=True, exist_ok=True)
        existing = [f"{name}_{rate}.{ext}"
                    for rate in rates
                    for name, ext in (("frames", "npz"), ("pairs", "npz"),
                                      ("paths", "json"), ("stats", "json"))
                    if (args.out_dir / f"{name}_{rate}.{ext}").exists()]
        if existing and not args.overwrite:
            print("Fehler: Ausgabedateien existieren bereits (--overwrite fehlt): "
                  + ", ".join(existing), file=sys.stderr)
            return 2

    t0 = time.perf_counter()
    for rate in rates:
        try:
            prepare_rate(rate, args)
        except FileNotFoundError as exc:
            print(f"Fehler: {exc}", file=sys.stderr)
            return 1
    print(f"Gesamtlaufzeit: {time.perf_counter() - t0:.1f} s", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
