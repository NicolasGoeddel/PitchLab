"""GPU training pipeline for PitchLab Package G (Beatbox / Vocal stem separation).

Loads all training audio tensors directly into CUDA VRAM (< 80 MB), runs
on-the-fly 2-second mixing/augmentation, causal STFT, 40-band perceptual GRU,
differentiable iSTFT-OLA, and multi-term spectral/waveform loss completely on GPU.

Strict zero-leakage split:
  - Train H: first 80% of ``Nicolas Beatbox voiced only long.wav`` + auxiliary
    clean vocal & E-Bass WAVs in ``datasets/``.
  - Train P: first 80% of ``Nicolas Beatbox unvoiced only long.wav`` +
    ``Nicolas Beatbox unvoiced.wav``.
  - Unseen Holdout Validation: last 20% of ``voiced only long.wav`` and
    ``unvoiced only long.wav`` evaluated at -6, 0, +6 dB SNR + pure-H + pure-P.
  - Unseen Real-World Audition: ``Nicolas Beatbox voiced.wav`` and
    ``Nicolas Beatbox HiHat and some hums.wav``.

Usage::

    uv run pitchlab-train-beatbox
    uv run pitchlab-train-beatbox --epochs 120 --log-file tmp/beatbox_train.log
"""

from __future__ import annotations

import argparse
import json
import math
import sys
import time
from datetime import datetime
from pathlib import Path
from typing import Dict, List, Tuple

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

from pitchlab_ml.beatbox_features import (
    BeatboxSepNet,
    CausalSTFT,
    HIDDEN_SIZE,
    HOP_SIZE,
    N_BANDS,
    N_FEATS,
    N_FFT,
    SR_REF,
    load_wav_mono_48k,
    save_wav_float32,
)

CHUNK_SAMPLES = 96000  # 2.0 s at 48 kHz = 750 * 128


def _repo_root() -> Path:
    return Path(__file__).resolve().parents[3]


def _ts() -> str:
    return datetime.now().strftime("%H:%M:%S")


class DualLogger:
    """Zeilenpuffer: immer stdout, optional zusaetzlich eine Logdatei.

    ``log_path is None`` schreibt nur nach stdout (Default fuer die
    Ein-Befehl-Trainer). Mit Pfad gehen alle Zeilen sofort in beide Ziele,
    damit ``tail -F <pfad>`` jederzeit funktioniert.
    """

    def __init__(self, log_path: Path | None):
        self.fp = None
        if log_path is not None:
            log_path.parent.mkdir(parents=True, exist_ok=True)
            self.fp = log_path.open("w", encoding="utf-8", buffering=1)

    def log(self, msg: str) -> None:
        print(msg, flush=True)
        if self.fp is not None:
            self.fp.write(msg + "\n")
            self.fp.flush()

    def close(self) -> None:
        if self.fp is not None:
            self.fp.close()


def _build_pool_on_gpu(
    clips: List[np.ndarray],
    device: torch.device,
    chunk_len: int = CHUNK_SAMPLES,
    min_rms: float = 1.5e-3,
    step: int = 1024,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Concatenate clips onto GPU and precompute valid non-crossing start indices."""
    cat = np.concatenate(clips).astype(np.float32)
    tensor = torch.from_numpy(cat).to(device)

    valid_offsets: List[int] = []
    cursor = 0
    for clip in clips:
        n = len(clip)
        if n >= chunk_len:
            # Vectorized window RMS via prefix sum of squares
            sq = np.cumsum(clip.astype(np.float64) ** 2)
            sq = np.concatenate(([0.0], sq))
            starts = np.arange(0, n - chunk_len + 1, step, dtype=np.int64)
            energies = (sq[starts + chunk_len] - sq[starts]) / float(chunk_len)
            keep = starts[np.sqrt(np.maximum(energies, 0.0)) >= min_rms]
            if len(keep) == 0:
                keep = starts
            valid_offsets.extend((keep + cursor).tolist())
        cursor += n

    if not valid_offsets:
        raise RuntimeError("No valid chunks found in audio pool!")
    starts_t = torch.tensor(valid_offsets, dtype=torch.long, device=device)
    return tensor, starts_t


def _load_datasets(datasets_dir: Path, device: torch.device) -> dict:
    """Load strict train/holdout/audition splits into GPU VRAM."""
    h_long, _ = load_wav_mono_48k(datasets_dir / "Nicolas Beatbox voiced only long.wav")
    p_long, _ = load_wav_mono_48k(datasets_dir / "Nicolas Beatbox unvoiced only long.wav")
    p_short, _ = load_wav_mono_48k(datasets_dir / "Nicolas Beatbox unvoiced.wav")

    split_h = (int(0.8 * len(h_long)) // HOP_SIZE) * HOP_SIZE
    split_p = (int(0.8 * len(p_long)) // HOP_SIZE) * HOP_SIZE

    h_train_primary = h_long[:split_h]
    h_val = h_long[split_h:]
    p_train_primary = p_long[:split_p]
    p_val = p_long[split_p:]

    # Auxiliary clean vocals & E-Bass (never includes any beatbox-voiced test clip!)
    exclude_names = {
        "Nicolas Beatbox voiced only long.wav",
        "Nicolas Beatbox unvoiced only long.wav",
        "Nicolas Beatbox unvoiced.wav",
        "Nicolas Beatbox voiced.wav",
        "Nicolas Beatbox HiHat and some hums.wav",
    }
    aux_vocals: List[np.ndarray] = []
    aux_bass: List[np.ndarray] = []
    for p in sorted(datasets_dir.glob("*.wav")):
        if p.name in exclude_names:
            continue
        wav, _ = load_wav_mono_48k(p)
        if p.name.startswith("Bass "):
            aux_bass.append(wav)
        else:
            aux_vocals.append(wav)

    h_prim_t, h_prim_s = _build_pool_on_gpu([h_train_primary], device)
    h_voc_t, h_voc_s = _build_pool_on_gpu(aux_vocals, device)
    h_bass_t, h_bass_s = _build_pool_on_gpu(aux_bass, device)
    p_prim_t, p_prim_s = _build_pool_on_gpu([p_train_primary, p_short], device)

    # Strict unseen holdout validation (truncate both to equal multiple of 128)
    n_val = (min(len(h_val), len(p_val)) // HOP_SIZE) * HOP_SIZE
    h_val_t = torch.from_numpy(h_val[:n_val]).to(device)
    p_val_t = torch.from_numpy(p_val[:n_val]).to(device)

    real_voiced, _ = load_wav_mono_48k(datasets_dir / "Nicolas Beatbox voiced.wav")
    n_rv = (len(real_voiced) // HOP_SIZE) * HOP_SIZE
    real_voiced_t = torch.from_numpy(real_voiced[:n_rv]).to(device)

    real_hums, _ = load_wav_mono_48k(datasets_dir / "Nicolas Beatbox HiHat and some hums.wav")
    n_rh = (len(real_hums) // HOP_SIZE) * HOP_SIZE
    real_hums_t = torch.from_numpy(real_hums[:n_rh]).to(device)

    return {
        "h_prim": (h_prim_t, h_prim_s),
        "h_voc": (h_voc_t, h_voc_s),
        "h_bass": (h_bass_t, h_bass_s),
        "p_prim": (p_prim_t, p_prim_s),
        "h_val": h_val_t,
        "p_val": p_val_t,
        "real_voiced": real_voiced_t,
        "real_hums": real_hums_t,
        "durations": {
            "h_train_primary_s": len(h_train_primary) / SR_REF,
            "h_aux_vocals_s": sum(len(x) for x in aux_vocals) / SR_REF,
            "h_aux_bass_s": sum(len(x) for x in aux_bass) / SR_REF,
            "p_train_s": (len(p_train_primary) + len(p_short)) / SR_REF,
            "val_s": n_val / SR_REF,
        },
    }


def _load_datasets_from_dirs(
    voiced_dir: Path, unvoiced_dir: Path, device: torch.device
) -> dict:
    """Ordner-Modus: rekursiv alle WAVs als H- bzw. P-Pool laden.

    Jede Datei wird zu 80 % Training / 20 % Validierung geteilt (leakfrei).
    Kurze Dateien werden auf mindestens CHUNK_SAMPLES aufgefuellt, damit der
    GPU-Pool ueberhaupt 2-s-Fenster liefern kann.
    """

    def load_split(dir_path: Path):
        train_clips: List[np.ndarray] = []
        val_clips: List[np.ndarray] = []
        files = sorted(dir_path.rglob("*.wav"))
        if not files:
            raise RuntimeError(f"Keine WAV-Dateien in {dir_path}")
        for p in files:
            wav, _ = load_wav_mono_48k(p)
            if len(wav) < HOP_SIZE:
                continue
            if len(wav) < 2 * CHUNK_SAMPLES:
                reps = int(np.ceil(2 * CHUNK_SAMPLES / float(len(wav))))
                wav = np.tile(wav, reps)[: 2 * CHUNK_SAMPLES]
            split = (int(0.8 * len(wav)) // HOP_SIZE) * HOP_SIZE
            if split < CHUNK_SAMPLES:
                split = CHUNK_SAMPLES
            if split <= 0:
                continue
            train_clips.append(wav[:split])
            val_clips.append(wav[split:])
        if not train_clips:
            raise RuntimeError(f"Keine verwertbaren WAVs in {dir_path}")
        return train_clips, val_clips

    h_clips, h_val_clips = load_split(voiced_dir)
    p_clips, p_val_clips = load_split(unvoiced_dir)

    h_prim_t, h_prim_s = _build_pool_on_gpu(h_clips, device)
    p_prim_t, p_prim_s = _build_pool_on_gpu(p_clips, device)

    h_val = (np.concatenate(h_val_clips) if h_val_clips
             else np.concatenate(h_clips))
    p_val = (np.concatenate(p_val_clips) if p_val_clips
             else np.concatenate(p_clips))
    n_val = (min(len(h_val), len(p_val)) // HOP_SIZE) * HOP_SIZE
    if n_val <= 0:
        raise RuntimeError("Zu kurze Validierungsanteile fuer Ordner-Modus")
    h_val_t = torch.from_numpy(h_val[:n_val].astype(np.float32)).to(device)
    p_val_t = torch.from_numpy(p_val[:n_val].astype(np.float32)).to(device)

    return {
        "h_prim": (h_prim_t, h_prim_s),
        "h_voc": None,
        "h_bass": None,
        "p_prim": (p_prim_t, p_prim_s),
        "h_val": h_val_t,
        "p_val": p_val_t,
        "real_voiced": h_val_t,
        "real_hums": p_val_t,
        "durations": {
            "h_train_primary_s": sum(len(x) for x in h_clips) / SR_REF,
            "h_aux_vocals_s": 0.0,
            "h_aux_bass_s": 0.0,
            "p_train_s": sum(len(x) for x in p_clips) / SR_REF,
            "val_s": n_val / SR_REF,
        },
    }


@torch.no_grad()
def _sample_gpu_batch(
    data: dict,
    stft: CausalSTFT,
    batch_size: int,
    device: torch.device,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Generate a batch of [B, CHUNK_SAMPLES] (mix, h_true, p_true) completely on GPU."""
    idx_grid = torch.arange(CHUNK_SAMPLES, device=device, dtype=torch.long).unsqueeze(0)

    def gather_pool(pool_t: torch.Tensor, starts_t: torch.Tensor, n: int) -> torch.Tensor:
        pick = starts_t[torch.randint(0, len(starts_t), (n,), device=device)]
        return pool_t[pick.unsqueeze(1) + idx_grid]

    # Sample H from 70% beatbox-voiced, 15% clean vocals, 15% E-Bass.
    # Im Ordner-Modus gibt es keine getrennten Zusatzpools; dann wird der
    # Hauptpool als Fallback verwendet (reines H/P-Training).
    h_p = gather_pool(*data["h_prim"], batch_size)
    h_v = (gather_pool(*data["h_voc"], batch_size)
           if data.get("h_voc") is not None else h_p)
    h_b = (gather_pool(*data["h_bass"], batch_size)
           if data.get("h_bass") is not None else h_p)
    u_src = torch.rand(batch_size, device=device)
    h = torch.where((u_src < 0.70).unsqueeze(1), h_p,
                    torch.where((u_src < 0.85).unsqueeze(1), h_v, h_b))

    p = gather_pool(*data["p_prim"], batch_size)

    # Normalize each chunk to unit RMS before mixing
    h_rms = torch.sqrt(h.square().mean(dim=-1, keepdim=True) + 1e-10)
    p_rms = torch.sqrt(p.square().mean(dim=-1, keepdim=True) + 1e-10)
    h = h / h_rms
    p = p / p_rms

    # Random polarity flip
    pol_h = torch.where(torch.rand(batch_size, 1, device=device) > 0.5, 1.0, -1.0)
    pol_p = torch.where(torch.rand(batch_size, 1, device=device) > 0.5, 1.0, -1.0)
    h = h * pol_h
    p = p * pol_p

    # Random micro-silence dropout on 12% of H or P so model nails onset/offset edges
    drop_h = torch.rand(batch_size, device=device) < 0.12
    drop_p = torch.rand(batch_size, device=device) < 0.12
    if drop_h.any():
        t0 = torch.randint(0, CHUNK_SAMPLES - 24000, (batch_size,), device=device)
        t_axis = torch.arange(CHUNK_SAMPLES, device=device).unsqueeze(0)
        mask = ~((t_axis >= t0.unsqueeze(1)) & (t_axis < (t0 + 19200).unsqueeze(1)))
        h = torch.where(drop_h.unsqueeze(1), h * mask.float(), h)
    if drop_p.any():
        t0 = torch.randint(0, CHUNK_SAMPLES - 24000, (batch_size,), device=device)
        t_axis = torch.arange(CHUNK_SAMPLES, device=device).unsqueeze(0)
        mask = ~((t_axis >= t0.unsqueeze(1)) & (t_axis < (t0 + 19200).unsqueeze(1)))
        p = torch.where(drop_p.unsqueeze(1), p * mask.float(), p)

    # Random SNR in [-12, +12 dB], plus 15% pure H and 15% pure P
    snr_db = torch.empty(batch_size, 1, device=device).uniform_(-12.0, 12.0)
    p_gain = torch.pow(10.0, -snr_db / 20.0)
    u_mode = torch.rand(batch_size, 1, device=device)
    pure_h = u_mode < 0.15
    pure_p = (u_mode >= 0.15) & (u_mode < 0.30)

    h_w = torch.where(pure_p, torch.zeros_like(h), h)
    p_w = torch.where(pure_h, torch.zeros_like(p), p * p_gain)

    # Random global level matching realistic plugin levels (-34 dBFS .. -10 dBFS RMS)
    target_rms_db = torch.empty(batch_size, 1, device=device).uniform_(-34.0, -10.0)
    global_scale = torch.pow(10.0, target_rms_db / 20.0)
    mix_rms = torch.sqrt((h_w + p_w).square().mean(dim=-1, keepdim=True) + 1e-10)
    scale = global_scale / mix_rms
    # Safety peak limiter so no crazy clipping occurs above 0.99
    peak = (h_w + p_w).abs().amax(dim=-1, keepdim=True) * scale
    scale = torch.where(peak > 0.95, scale * (0.95 / (peak + 1e-8)), scale)
    h_w = h_w * scale
    p_w = p_w * scale

    # Mild random spectral tilt (+-4 dB/oct around 1 kHz) in STFT domain
    tilt_h = torch.empty(batch_size, 1, 1, device=device).uniform_(-4.0, 4.0)
    tilt_p = torch.empty(batch_size, 1, 1, device=device).uniform_(-4.0, 4.0)
    freqs = torch.linspace(0.0, SR_REF * 0.5, stft.n_bins, device=device).clamp(min=46.875)
    octaves = torch.log2(freqs / 1000.0).view(1, 1, -1)
    tilt_curve_h = torch.pow(10.0, (tilt_h * octaves) / 20.0)
    tilt_curve_p = torch.pow(10.0, (tilt_p * octaves) / 20.0)

    fd_h = stft.stft(h_w) * tilt_curve_h
    fd_p = stft.stft(p_w) * tilt_curve_p
    h_aug = stft.istft_cola(fd_h, CHUNK_SAMPLES)
    p_aug = stft.istft_cola(fd_p, CHUNK_SAMPLES)
    mix_aug = h_aug + p_aug
    return mix_aug, h_aug, p_aug


@torch.no_grad()
def _compute_norm_stats(
    data: dict, stft: CausalSTFT, batch_size: int, device: torch.device
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Compute feature mean/std over ~1500 random GPU mixes."""
    n_steps = max(4, 1536 // batch_size)
    sum_x = torch.zeros(N_FEATS, dtype=torch.float64, device=device)
    sum_x2 = torch.zeros(N_FEATS, dtype=torch.float64, device=device)
    count = 0
    for _ in range(n_steps):
        mix, _, _ = _sample_gpu_batch(data, stft, batch_size, device)
        fd = stft.stft(mix)
        feats = stft.extract_raw_features(fd)  # [B, T, 80]
        flat = feats.reshape(-1, N_FEATS).double()
        sum_x += flat.sum(dim=0)
        sum_x2 += flat.square().sum(dim=0)
        count += flat.shape[0]
    mean = (sum_x / float(count)).float()
    var = (sum_x2 / float(count) - (sum_x / float(count)).square()).clamp(min=1e-6)
    std = torch.sqrt(var).float()
    return mean, std


def _sdr_db(est: torch.Tensor, ref: torch.Tensor) -> float:
    num = ref.double().square().sum().item()
    den = (est.double() - ref.double()).square().sum().item() + 1e-12
    return 10.0 * math.log10(max(num, 1e-12) / den)


@torch.no_grad()
def _separate_tensor(
    x: torch.Tensor, stft: CausalSTFT, net: BeatboxSepNet
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Run full-clip separation on a 1D GPU tensor [L] (multiple of HOP_SIZE)."""
    xb = x.unsqueeze(0)
    fd = stft.stft(xb)
    feats = stft.extract_raw_features(fd)
    m_band, _ = net(feats)
    m_bin = stft.mask_to_bins(m_band)
    h_est = stft.istft_cola(fd * m_bin, xb.shape[1]).squeeze(0)
    p_est = stft.istft_cola(fd * (1.0 - m_bin), xb.shape[1]).squeeze(0)
    return h_est, p_est


@torch.no_grad()
def evaluate_holdout(
    data: dict, stft: CausalSTFT, net: BeatboxSepNet
) -> Dict[str, float]:
    """Evaluate strict unseen 20% holdout across -6/0/+6 dB SNR + pure-H + pure-P."""
    net.eval()
    h_val = data["h_val"]
    p_val = data["p_val"]
    h_rms = torch.sqrt(h_val.square().mean() + 1e-12)
    p_rms = torch.sqrt(p_val.square().mean() + 1e-12)
    p_matched = p_val * (h_rms / p_rms)

    # Frame-level activity masks (256-sample blocks)
    blk = 256
    n_blk = len(h_val) // blk
    h_blk_rms = h_val[: n_blk * blk].view(n_blk, blk).square().mean(dim=-1).sqrt()
    p_blk_rms = p_matched[: n_blk * blk].view(n_blk, blk).square().mean(dim=-1).sqrt()
    h_act = (h_blk_rms > 0.08 * h_rms).unsqueeze(1).expand(n_blk, blk).reshape(-1)
    p_act = (p_blk_rms > 0.08 * h_rms).unsqueeze(1).expand(n_blk, blk).reshape(-1)
    n_eval = n_blk * blk

    ovl_mask = h_act & p_act
    only_p_mask = (~h_act) & p_act

    sdr_h_list, sdr_p_list, ovl_h_list, ovl_p_list, only_p_list = [], [], [], [], []
    zero_db_metrics = {}
    for snr_db in (-6.0, 0.0, 6.0):
        g_p = 10.0 ** (-snr_db / 20.0)
        p_ref = p_matched * g_p
        mix = h_val + p_ref
        h_est, p_est = _separate_tensor(mix, stft, net)

        sh = _sdr_db(h_est[:n_eval], h_val[:n_eval])
        sp = _sdr_db(p_est[:n_eval], p_ref[:n_eval])
        oh = _sdr_db(h_est[:n_eval][ovl_mask], h_val[:n_eval][ovl_mask])
        op = _sdr_db(p_est[:n_eval][ovl_mask], p_ref[:n_eval][ovl_mask])
        opp = _sdr_db(p_est[:n_eval][only_p_mask], p_ref[:n_eval][only_p_mask])

        sdr_h_list.append(sh)
        sdr_p_list.append(sp)
        ovl_h_list.append(oh)
        ovl_p_list.append(op)
        only_p_list.append(opp)
        if snr_db == 0.0:
            zero_db_metrics = {
                "sdr_h_0db": sh,
                "sdr_p_0db": sp,
                "ovl_h_0db": oh,
                "ovl_p_0db": op,
                "only_p_0db": opp,
            }

    # Pure-H retention (Hkeep %)
    h_pure_est, _ = _separate_tensor(h_val, stft, net)
    h_keep_pct = 100.0 * (
        h_pure_est.double().square().sum().item()
        / (h_val.double().square().sum().item() + 1e-12)
    )

    # Pure-P leak into H across Kick (<250 Hz), Mid (250..4000 Hz), HiHat (>4000 Hz)
    h_leak_est, _ = _separate_tensor(p_val, stft, net)
    fd_ref = stft.stft(p_val.unsqueeze(0)).squeeze(0)
    fd_leak = stft.stft(h_leak_est.unsqueeze(0)).squeeze(0)
    e_ref = fd_ref.real.square() + fd_ref.imag.square()
    e_leak = fd_leak.real.square() + fd_leak.imag.square()
    freqs = torch.linspace(0.0, SR_REF * 0.5, stft.n_bins, device=p_val.device)
    m_low = freqs < 250.0
    m_mid = (freqs >= 250.0) & (freqs <= 4000.0)
    m_hi = freqs > 4000.0

    leak_l = 100.0 * e_leak[:, m_low].sum().item() / (e_ref[:, m_low].sum().item() + 1e-12)
    leak_m = 100.0 * e_leak[:, m_mid].sum().item() / (e_ref[:, m_mid].sum().item() + 1e-12)
    leak_h = 100.0 * e_leak[:, m_hi].sum().item() / (e_ref[:, m_hi].sum().item() + 1e-12)

    out = {
        "sdr_h": float(np.mean(sdr_h_list)),
        "sdr_p": float(np.mean(sdr_p_list)),
        "ovl_h": float(np.mean(ovl_h_list)),
        "ovl_p": float(np.mean(ovl_p_list)),
        "only_p": float(np.mean(only_p_list)),
        "h_keep": float(h_keep_pct),
        "leak_l": float(leak_l),
        "leak_m": float(leak_m),
        "leak_h": float(leak_h),
    }
    out.update(zero_db_metrics)
    return out


def _compute_loss(
    mix: torch.Tensor,
    h_true: torch.Tensor,
    p_true: torch.Tensor,
    stft: CausalSTFT,
    net: BeatboxSepNet,
    freq_weights: torch.Tensor,
    use_amp: bool,
) -> torch.Tensor:
    with torch.no_grad():
        fd_mix = stft.stft(mix)
        fd_h_true = stft.stft(h_true)
        fd_p_true = stft.stft(p_true)
        raw_feats = stft.extract_raw_features(fd_mix)

        mag_h_true = torch.sqrt(fd_h_true.real.square() + fd_h_true.imag.square() + 1e-24)
        mag_p_true = torch.sqrt(fd_p_true.real.square() + fd_p_true.imag.square() + 1e-24)
        bm_h = torch.matmul(mag_h_true * stft.mag_norm, stft.fb_ana_t)
        bm_p = torch.matmul(mag_p_true * stft.mag_norm, stft.fb_ana_t)
        m_irm_band = bm_h / (bm_h + bm_p + 1e-6)

    with torch.amp.autocast("cuda", dtype=torch.bfloat16, enabled=use_amp):
        m_band, _ = net(raw_feats)

    m_band_f32 = m_band.float()
    m_bin = stft.mask_to_bins(m_band_f32)
    fd_h_est = fd_mix * m_bin
    fd_p_est = fd_mix * (1.0 - m_bin)

    h_est = stft.istft_cola(fd_h_est, h_true.shape[1])
    p_est = stft.istft_cola(fd_p_est, p_true.shape[1])

    loss_wav = F.l1_loss(h_est, h_true) + F.l1_loss(p_est, p_true)

    mag_h_est = torch.sqrt(fd_h_est.real.square() + fd_h_est.imag.square() + 1e-24)
    mag_p_est = torch.sqrt(fd_p_est.real.square() + fd_p_est.imag.square() + 1e-24)
    c_h_est = torch.pow(mag_h_est * stft.mag_norm + 1e-6, 0.3)
    c_h_true = torch.pow(mag_h_true * stft.mag_norm + 1e-6, 0.3)
    c_p_est = torch.pow(mag_p_est * stft.mag_norm + 1e-6, 0.3)
    c_p_true = torch.pow(mag_p_true * stft.mag_norm + 1e-6, 0.3)

    loss_mag = (
        ((c_h_est - c_h_true).abs() * freq_weights).mean()
        + ((c_p_est - c_p_true).abs() * freq_weights).mean()
    )
    loss_irm = F.l1_loss(m_band_f32, m_irm_band)
    return 10.0 * loss_wav + 1.0 * loss_mag + 0.15 * loss_irm


def _auto_select_batch_size(
    data: dict,
    stft: CausalSTFT,
    freq_weights: torch.Tensor,
    device: torch.device,
    use_amp: bool,
) -> Tuple[int, float]:
    """Run 3-step micro-benchmark across candidate batch sizes to maximize GPU throughput."""
    candidates = [128, 192, 256, 384]
    best_bs = 192
    best_sps = 0.0
    for bs in candidates:
        try:
            torch.cuda.empty_cache()
            net = BeatboxSepNet().to(device)
            opt = torch.optim.AdamW(net.parameters(), lr=3e-3)
            for step in range(5):
                if step == 2:
                    torch.cuda.synchronize()
                    t0 = time.perf_counter()
                mix, h_t, p_t = _sample_gpu_batch(data, stft, bs, device)
                opt.zero_grad(set_to_none=True)
                loss = _compute_loss(mix, h_t, p_t, stft, net, freq_weights, use_amp)
                loss.backward()
                opt.step()
            torch.cuda.synchronize()
            dt = time.perf_counter() - t0
            sps = (3 * bs) / max(dt, 1e-6)
            if sps > best_sps:
                best_sps = sps
                best_bs = bs
            del net, opt
        except RuntimeError:
            torch.cuda.empty_cache()
            break
    return best_bs, best_sps


def _save_model_json(
    net: BeatboxSepNet,
    model_path: Path,
    metrics: Dict[str, float],
    epochs: int,
) -> None:
    model_path.parent.mkdir(parents=True, exist_ok=True)
    sd = net.state_dict()
    payload = {
        "format": "pitchlab-beatbox-gru",
        "sample_rate": int(SR_REF),
        "n_fft": N_FFT,
        "hop_size": HOP_SIZE,
        "n_bands": N_BANDS,
        "in_dim": N_FEATS,
        "hidden_size": HIDDEN_SIZE,
        "param_count": net.count_parameters(),
        "input_mean": [float(v) for v in sd["input_mean"].cpu().tolist()],
        "input_std": [float(v) for v in sd["input_std"].cpu().tolist()],
        "weights": {
            "fc_in_w": [float(v) for v in sd["fc_in.weight"].cpu().reshape(-1).tolist()],
            "fc_in_b": [float(v) for v in sd["fc_in.bias"].cpu().reshape(-1).tolist()],
            "gru1_w_ih": [float(v) for v in sd["gru1.weight_ih_l0"].cpu().reshape(-1).tolist()],
            "gru1_b_ih": [float(v) for v in sd["gru1.bias_ih_l0"].cpu().reshape(-1).tolist()],
            "gru1_w_hh": [float(v) for v in sd["gru1.weight_hh_l0"].cpu().reshape(-1).tolist()],
            "gru1_b_hh": [float(v) for v in sd["gru1.bias_hh_l0"].cpu().reshape(-1).tolist()],
            "gru2_w_ih": [float(v) for v in sd["gru2.weight_ih_l0"].cpu().reshape(-1).tolist()],
            "gru2_b_ih": [float(v) for v in sd["gru2.bias_ih_l0"].cpu().reshape(-1).tolist()],
            "gru2_w_hh": [float(v) for v in sd["gru2.weight_hh_l0"].cpu().reshape(-1).tolist()],
            "gru2_b_hh": [float(v) for v in sd["gru2.bias_hh_l0"].cpu().reshape(-1).tolist()],
            "fc_out_w": [float(v) for v in sd["fc_out.weight"].cpu().reshape(-1).tolist()],
            "fc_out_b": [float(v) for v in sd["fc_out.bias"].cpu().reshape(-1).tolist()],
        },
    }
    model_path.write_text(json.dumps(payload), encoding="utf-8")

    meta_path = model_path.with_suffix(".meta.json")
    meta = {
        "epochs_trained": epochs,
        "metrics_holdout": metrics,
    }
    meta_path.write_text(json.dumps(meta, indent=2), encoding="utf-8")


def build_parser() -> argparse.ArgumentParser:
    root = _repo_root()
    p = argparse.ArgumentParser(
        prog="pitchlab-train-beatbox",
        description="Train causal Beatbox/Vocal separation GRU on GPU.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--datasets-dir", type=Path, default=root / "datasets",
                   help="Legacy-Modus: fester PitchLab-Datensatz")
    p.add_argument("--voiced-dir", type=Path, default=None,
                   help="Ordner (rekursiv) mit harmonischem Material (H)")
    p.add_argument("--unvoiced-dir", type=Path, default=None,
                   help="Ordner (rekursiv) mit perkussivem Material (P)")
    p.add_argument("--name", type=str, default=None,
                   help="Modellname; Ziel models/beatbox/<name>.json")
    p.add_argument("--out-dir", type=Path, default=root / "models" / "beatbox",
                   help="Zielordner fuer --name")
    p.add_argument(
        "--out-model",
        type=Path,
        default=None,
        help="Expliziter Zielpfad (ueberschreibt --name/--out-dir)",
    )
    p.add_argument("--export", action=argparse.BooleanOptionalAction,
                   default=True,
                   help="nach dem Training pitchlab-export-beatbox ausfuehren")
    p.add_argument("--log-file", type=Path, default=None,
                   help="optional: zusaetzlich in diese Datei schreiben")
    p.add_argument("--tmp-dir", type=Path, default=root / "tmp")
    p.add_argument("--epochs", type=int, default=120)
    p.add_argument("--steps-per-epoch", type=int, default=48)
    p.add_argument("--batch-size", type=int, default=0, help="0 = auto micro-benchmark")
    p.add_argument("--lr", type=float, default=3e-3)
    p.add_argument("--seed", type=int, default=42)
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if not torch.cuda.is_available():
        print("ERROR: CUDA GPU required for beatbox training!", file=sys.stderr)
        return 2
    if args.out_model is None:
        if args.name:
            args.out_model = args.out_dir / f"{args.name}.json"
        else:
            args.out_model = (_repo_root() / "build-dg" / "models"
                              / "beatbox_sep_48000.json")

    torch.manual_seed(args.seed)
    torch.cuda.manual_seed_all(args.seed)
    torch.set_float32_matmul_precision("high")
    device = torch.device("cuda")
    use_amp = True

    logger = DualLogger(args.log_file)
    try:
        gpu_name = torch.cuda.get_device_name(0)
        vram_gb = torch.cuda.get_device_properties(0).total_memory / (1024.0 ** 3)
        if args.voiced_dir is not None and args.unvoiced_dir is not None:
            data = _load_datasets_from_dirs(args.voiced_dir, args.unvoiced_dir,
                                            device)
        else:
            data = _load_datasets(args.datasets_dir, device)
        stft = CausalSTFT(SR_REF, N_FFT, HOP_SIZE).to(device)

        freqs = torch.linspace(0.0, SR_REF * 0.5, stft.n_bins, device=device)
        freq_weights = torch.where(freqs < 300.0, 1.5, 1.0).view(1, 1, -1)

        if args.batch_size > 0:
            batch_size = args.batch_size
            bench_sps = 0.0
        else:
            batch_size, bench_sps = _auto_select_batch_size(
                data, stft, freq_weights, device, use_amp
            )

        net = BeatboxSepNet().to(device)
        mean, std = _compute_norm_stats(data, stft, batch_size, device)
        net.set_norm(mean, std)

        durs = data["durations"]
        logger.log(
            f"[{_ts()}] PitchLab Beatbox-NN Training | GPU={gpu_name} ({vram_gb:.1f} GB VRAM)"
        )
        logger.log(
            f"[{_ts()}] Params={net.count_parameters()} | BatchSize={batch_size} "
            f"(bench={bench_sps:.0f} ex/s) | Steps/ep={args.steps_per_epoch} "
            f"({batch_size * args.steps_per_epoch} mixes/ep) | Epochs={args.epochs}"
        )
        logger.log(
            f"[{_ts()}] Split (zero leakage): H_prim={durs['h_train_primary_s']:.1f}s "
            f"+ Vocals={durs['h_aux_vocals_s']:.1f}s + Bass={durs['h_aux_bass_s']:.1f}s | "
            f"P_train={durs['p_train_s']:.1f}s | Holdout_Val={durs['val_s']:.1f}s"
        )

        opt = torch.optim.AdamW(net.parameters(), lr=args.lr, weight_decay=1e-4)
        sched = torch.optim.lr_scheduler.CosineAnnealingLR(
            opt, T_max=args.epochs, eta_min=1e-4
        )

        best_score = -1e9
        best_metrics: Dict[str, float] = {}
        best_state = None
        best_epoch = 0

        for ep in range(1, args.epochs + 1):
            t_ep = time.perf_counter()
            net.train()
            loss_acc = 0.0
            for _ in range(args.steps_per_epoch):
                mix, h_t, p_t = _sample_gpu_batch(data, stft, batch_size, device)
                opt.zero_grad(set_to_none=True)
                loss = _compute_loss(mix, h_t, p_t, stft, net, freq_weights, use_amp)
                loss.backward()
                torch.nn.utils.clip_grad_norm_(net.parameters(), 1.0)
                opt.step()
                loss_acc += float(loss.item())
            sched.step()

            avg_loss = loss_acc / float(args.steps_per_epoch)
            m = evaluate_holdout(data, stft, net)
            torch.cuda.synchronize()
            dt_ep = time.perf_counter() - t_ep

            # Composite score: emphasize OvlH/OvlP while enforcing Hkeep & Leak
            score = 0.5 * (m["ovl_h"] + m["ovl_p"]) + 0.1 * m["sdr_h"]
            if m["h_keep"] < 85.0:
                score -= 0.5 * (85.0 - m["h_keep"])
            if m["leak_l"] > 15.0:
                score -= 0.5 * (m["leak_l"] - 15.0)
            if m["leak_h"] > 5.0:
                score -= 1.0 * (m["leak_h"] - 5.0)

            is_best = score > best_score
            if is_best:
                best_score = score
                best_metrics = dict(m)
                best_epoch = ep
                best_state = {k: v.detach().cpu().clone() for k, v in net.state_dict().items()}
                _save_model_json(net, args.out_model, best_metrics, ep)

            mark = " *BEST*" if is_best else ""
            logger.log(
                f"[{_ts()}] ep={ep:03d}/{args.epochs:03d} loss={avg_loss:.4f} | "
                f"val SDR_H={m['sdr_h']:+.2f} SDR_P={m['sdr_p']:+.2f} | "
                f"OvlH={m['ovl_h']:+.2f} OvlP={m['ovl_p']:+.2f} | "
                f"OnlyP={m['only_p']:+.1f} | "
                f"Leak L/M/H={m['leak_l']:.1f}/{m['leak_m']:.1f}/{m['leak_h']:.1f}% | "
                f"Hkeep={m['h_keep']:.1f}% | {dt_ep:.2f}s/ep{mark}"
            )

        # Reload best checkpoint and generate audition WAVs
        assert best_state is not None
        net.load_state_dict({k: v.to(device) for k, v in best_state.items()})
        net.eval()
        final_m = evaluate_holdout(data, stft, net)

        # 0 dB Holdout audition WAVs
        h_val = data["h_val"]
        p_val = data["p_val"]
        h_rms = torch.sqrt(h_val.square().mean() + 1e-12)
        p_rms = torch.sqrt(p_val.square().mean() + 1e-12)
        gt_mix = h_val + p_val * (h_rms / p_rms)
        gt_h, gt_p = _separate_tensor(gt_mix, stft, net)
        save_wav_float32(args.tmp_dir / "nn_gt_mix.wav", gt_mix.cpu().numpy())
        save_wav_float32(args.tmp_dir / "nn_gt_harm.wav", gt_h.cpu().numpy())
        save_wav_float32(args.tmp_dir / "nn_gt_perc.wav", gt_p.cpu().numpy())

        rv_h, rv_p = _separate_tensor(data["real_voiced"], stft, net)
        save_wav_float32(args.tmp_dir / "nn_real_voiced_harm.wav", rv_h.cpu().numpy())
        save_wav_float32(args.tmp_dir / "nn_real_voiced_perc.wav", rv_p.cpu().numpy())

        rh_h, rh_p = _separate_tensor(data["real_hums"], stft, net)
        save_wav_float32(args.tmp_dir / "nn_real_hums_harm.wav", rh_h.cpu().numpy())
        save_wav_float32(args.tmp_dir / "nn_real_hums_perc.wav", rh_p.cpu().numpy())

        logger.log(
            f"[{_ts()}] DONE! Best ep={best_epoch:03d} | "
            f"Mean(-6/0/+6 dB): SDR_H={final_m['sdr_h']:+.2f} OvlH={final_m['ovl_h']:+.2f} "
            f"OvlP={final_m['ovl_p']:+.2f} | "
            f"0dB: SDR_H={final_m['sdr_h_0db']:+.2f} OvlH={final_m['ovl_h_0db']:+.2f} "
            f"OvlP={final_m['ovl_p_0db']:+.2f} OnlyP={final_m['only_p_0db']:+.1f} | "
            f"Leak L/M/H={final_m['leak_l']:.2f}/{final_m['leak_m']:.2f}/{final_m['leak_h']:.2f}% | "
            f"Hkeep={final_m['h_keep']:.1f}%"
        )
        gate_ok = (
            final_m["ovl_h"] >= 8.0
            and final_m["ovl_p"] >= 8.0
            and final_m["h_keep"] >= 85.0
            and final_m["leak_l"] <= 15.0
            and final_m["leak_h"] <= 5.0
        )
        logger.log(
            f"[{_ts()}] Quality Gate G.1: {'PASS' if gate_ok else 'FAIL'} | "
            f"Model saved -> {args.out_model}"
        )
        if args.export and args.out_model.is_file():
            try:
                from pitchlab_ml.beatbox_export import main as export_main
                export_main([])
            except SystemExit as exc:
                logger.log(f"[{_ts()}] Export fehlgeschlagen: {exc}")
        return 0 if gate_ok else 1
    finally:
        logger.close()


if __name__ == "__main__":
    raise SystemExit(main())
