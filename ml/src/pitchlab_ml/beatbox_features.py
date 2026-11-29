"""Shared STFT, 40-band perceptual filterbank, causal GRU model, and WAV IO
for PitchLab Package G (Beatbox / Vocal stem separation).

All mathematical definitions (window, COLA scaling, 40 perceptual bands,
bin<->band piecewise-linear interpolation, log+delta features, and PyTorch GRU)
match ``src/dsp/pl_beatbox_sep.c`` identically so C11 inference achieves
< 1e-4 parity with PyTorch.
"""

from __future__ import annotations

import math
import struct
from pathlib import Path
from typing import Tuple

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

SR_REF = 48000.0
N_FFT = 1024
HOP_SIZE = 128
N_BINS = N_FFT // 2 + 1  # 513
N_BANDS = 40
N_FEATS = 2 * N_BANDS    # 80 (40 log-mag + 40 causal delta)
HIDDEN_SIZE = 48
LOG_EPS = 1e-5
MAG_NORM = 2.0 / float(N_FFT)


def load_wav_mono_48k(path: Path) -> Tuple[np.ndarray, int]:
    """Load PCM16/24/32 or IEEE float32 WAV as mono float32 numpy array."""
    raw_bytes = path.read_bytes()
    if len(raw_bytes) < 12 or raw_bytes[:4] != b"RIFF" or raw_bytes[8:12] != b"WAVE":
        raise ValueError(f"Not a valid RIFF/WAVE file: {path}")

    pos = 12
    fmt_tag = None
    channels = 1
    sr = 48000
    bits = 32
    data_bytes = b""

    while pos + 8 <= len(raw_bytes):
        cid, csz = struct.unpack_from("<4sI", raw_bytes, pos)
        pos += 8
        chunk = raw_bytes[pos:pos + csz]
        if cid == b"fmt " and len(chunk) >= 16:
            fmt_tag, channels, sr, _, _, bits = struct.unpack_from("<HHIIHH", chunk, 0)
            if fmt_tag == 0xFFFE and len(chunk) >= 40:
                sub_tag = struct.unpack_from("<H", chunk, 24)[0]
                fmt_tag = sub_tag
        elif cid == b"data":
            data_bytes = chunk
        pos += csz + (csz & 1)

    if fmt_tag is None or not data_bytes:
        raise ValueError(f"Missing fmt/data chunk in WAV: {path}")

    if fmt_tag == 3 and bits == 32:
        arr = np.frombuffer(data_bytes, dtype="<f4").astype(np.float32, copy=True)
    elif fmt_tag == 1 and bits == 16:
        arr = np.frombuffer(data_bytes, dtype="<i2").astype(np.float32) / 32768.0
    elif fmt_tag == 1 and bits == 32:
        arr = np.frombuffer(data_bytes, dtype="<i4").astype(np.float32) / 2147483648.0
    elif fmt_tag == 1 and bits == 24:
        b = np.frombuffer(data_bytes, dtype=np.uint8).reshape(-1, 3)
        i32 = (
            b[:, 0].astype(np.int32)
            | (b[:, 1].astype(np.int32) << 8)
            | (b[:, 2].astype(np.int8).astype(np.int32) << 16)
        )
        arr = i32.astype(np.float32) / 8388608.0
    else:
        raise ValueError(f"Unsupported WAV format tag={fmt_tag} bits={bits}: {path}")

    if channels > 1:
        n_frames = len(arr) // channels
        arr = arr[: n_frames * channels].reshape(n_frames, channels).mean(axis=1)

    if sr != int(SR_REF):
        # Simple linear resample if an auxiliary file happens not to be 48 kHz
        n_out = int(round(len(arr) * SR_REF / float(sr)))
        x_old = np.linspace(0.0, 1.0, len(arr), endpoint=False)
        x_new = np.linspace(0.0, 1.0, n_out, endpoint=False)
        arr = np.interp(x_new, x_old, arr).astype(np.float32)
        sr = int(SR_REF)

    return arr.astype(np.float32, copy=False), sr


def save_wav_float32(path: Path, samples: np.ndarray, sr: int = 48000) -> None:
    """Write mono IEEE float32 WAV."""
    path.parent.mkdir(parents=True, exist_ok=True)
    x = np.asarray(samples, dtype="<f4").ravel()
    data_size = x.nbytes
    riff_size = 36 + data_size
    header = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        riff_size,
        b"WAVE",
        b"fmt ",
        16,
        3,          # IEEE float
        1,          # mono
        int(sr),
        int(sr) * 4,
        4,
        32,
        b"data",
        data_size,
    )
    with path.open("wb") as f:
        f.write(header)
        f.write(x.tobytes())


def band_centers_hz() -> np.ndarray:
    """Return the 40 perceptual band center frequencies in Hz.

    Bands 0..15: exact 1-bin spacing at 48 kHz / 1024 (0 .. 703.125 Hz) so
    kick fundamentals vs bass harmonics are never blurred together.
    Bands 16..39: log-spaced from 750 Hz to 24000 Hz.
    """
    fc = np.zeros(N_BANDS, dtype=np.float64)
    bin_hz = SR_REF / float(N_FFT)  # 46.875 Hz
    for b in range(16):
        fc[b] = float(b) * bin_hz
    ratio = 24000.0 / 750.0
    for b in range(16, N_BANDS):
        t = float(b - 16) / float(N_BANDS - 1 - 16)
        fc[b] = 750.0 * (ratio ** t)
    return fc


def build_band_matrices(
    sample_rate: float = SR_REF, n_fft: int = N_FFT
) -> Tuple[np.ndarray, np.ndarray]:
    """Build exact bin->band analysis matrix [40, n_bins] and band->bin
    synthesis interpolation matrix [n_bins, 40] in float32.

    Uses the exact same closed-form piecewise-linear formulas as C11.
    """
    n_bins = n_fft // 2 + 1
    fc = band_centers_hz()
    fb_syn = np.zeros((n_bins, N_BANDS), dtype=np.float64)
    w_ana = np.zeros((N_BANDS, n_bins), dtype=np.float64)

    for k in range(n_bins):
        f = float(k) * float(sample_rate) / float(n_fft)
        if f <= fc[0]:
            b0 = 0
            w0 = 1.0
        elif f >= fc[N_BANDS - 1]:
            b0 = N_BANDS - 2
            w0 = 0.0
        else:
            b0 = 0
            while b0 + 1 < N_BANDS - 1 and f > fc[b0 + 1]:
                b0 += 1
            denom = fc[b0 + 1] - fc[b0]
            t = (f - fc[b0]) / denom if denom > 0.0 else 0.0
            if t < 0.0:
                t = 0.0
            elif t > 1.0:
                t = 1.0
            w0 = 1.0 - t

        w1 = 1.0 - w0
        fb_syn[k, b0] = w0
        fb_syn[k, b0 + 1] = w1
        w_ana[b0, k] += w0
        w_ana[b0 + 1, k] += w1

    for b in range(N_BANDS):
        s = float(w_ana[b].sum())
        if s > 1e-12:
            w_ana[b] /= s
        else:
            k_near = int(round(fc[b] * float(n_fft) / float(sample_rate)))
            k_near = max(0, min(n_bins - 1, k_near))
            w_ana[b, k_near] = 1.0

    return w_ana.astype(np.float32), fb_syn.astype(np.float32)


def periodic_hann_window(n_fft: int = N_FFT) -> np.ndarray:
    """Periodic Hann window matching w[n] = 0.5 * (1 - cos(2*pi*n/N))."""
    n = np.arange(n_fft, dtype=np.float64)
    w = 0.5 * (1.0 - np.cos(2.0 * math.pi * n / float(n_fft)))
    return w.astype(np.float32)


def cola_scale(window: np.ndarray, hop_size: int = HOP_SIZE) -> float:
    """Exact COLA synthesis normalization: hop / sum(w^2)."""
    return float(hop_size) / float(np.sum(window.astype(np.float64) ** 2))


class CausalSTFT(nn.Module):
    """GPU/CPU causal STFT + WOLA iSTFT matching C11 pl_beatbox_sep frame-for-frame."""

    def __init__(self, sample_rate: float = SR_REF, n_fft: int = N_FFT, hop_size: int = HOP_SIZE):
        super().__init__()
        self.sample_rate = float(sample_rate)
        self.n_fft = int(n_fft)
        self.hop_size = int(hop_size)
        self.n_bins = self.n_fft // 2 + 1
        self.pad_left = self.n_fft - self.hop_size
        self.mag_norm = 2.0 / float(self.n_fft)

        w = periodic_hann_window(self.n_fft)
        cscale = cola_scale(w, self.hop_size)
        fb_ana, fb_syn = build_band_matrices(self.sample_rate, self.n_fft)

        self.register_buffer("window", torch.from_numpy(w))
        self.register_buffer("syn_window", torch.from_numpy(w * cscale))
        self.register_buffer("fb_ana_t", torch.from_numpy(fb_ana.T))  # [n_bins, 40]
        self.register_buffer("fb_syn_t", torch.from_numpy(fb_syn.T))  # [40, n_bins]

    def stft(self, x: torch.Tensor) -> torch.Tensor:
        """Compute causal STFT of [B, L] (L multiple of hop_size) -> [B, T, n_bins] complex.

        Pads left and right by ``N - hop`` so frame 0 matches C11 call 0
        (``[0*(N-hop), x[0:hop]]``) and trailing frames complete the OLA tail.
        """
        x_pad = F.pad(x, (self.pad_left, self.pad_left))
        frames = x_pad.unfold(dimension=-1, size=self.n_fft, step=self.hop_size)
        win_frames = frames * self.window
        return torch.fft.rfft(win_frames, dim=-1)

    def extract_raw_features(self, fd: torch.Tensor, eps_grad: float = 1e-24) -> torch.Tensor:
        """Extract unnormalized [B, T, 80] features (40 log-mag + 40 causal delta)."""
        mag = torch.sqrt(fd.real.square() + fd.imag.square() + eps_grad) * self.mag_norm
        band_mag = torch.matmul(mag, self.fb_ana_t)
        log_mag = torch.log(band_mag + LOG_EPS)

        log_silence = math.log(LOG_EPS)
        delta = torch.empty_like(log_mag)
        delta[:, 0, :] = log_mag[:, 0, :] - log_silence
        delta[:, 1:, :] = log_mag[:, 1:, :] - log_mag[:, :-1, :]
        return torch.cat([log_mag, delta], dim=-1)

    def istft_cola(self, fd: torch.Tensor, orig_len: int) -> torch.Tensor:
        """Causal WOLA iSTFT from [B, T, n_bins] complex -> [B, orig_len] time-aligned."""
        td = torch.fft.irfft(fd, n=self.n_fft, dim=-1) * self.syn_window  # [B, T, N]
        t_frames = td.shape[1]
        out_len = t_frames * self.hop_size + self.pad_left
        # F.fold expects [B, C*kH*kW, L_blocks]
        folded = F.fold(
            td.transpose(1, 2),
            output_size=(1, out_len),
            kernel_size=(1, self.n_fft),
            stride=(1, self.hop_size),
        )
        # Squeeze [B, 1, 1, out_len] -> [B, out_len] and crop away pad_left
        y = folded.squeeze(1).squeeze(1)
        return y[:, self.pad_left:self.pad_left + orig_len]

    def mask_to_bins(self, m_band: torch.Tensor) -> torch.Tensor:
        """Interpolate [B, T, 40] band masks to [B, T, n_bins] bin masks."""
        return torch.matmul(m_band, self.fb_syn_t)


class BeatboxSepNet(nn.Module):
    """Compact causal 2-layer GRU separator (~34,072 params)."""

    def __init__(
        self,
        in_dim: int = N_FEATS,
        hidden_size: int = HIDDEN_SIZE,
        out_dim: int = N_BANDS,
    ):
        super().__init__()
        self.in_dim = int(in_dim)
        self.hidden_size = int(hidden_size)
        self.out_dim = int(out_dim)

        self.fc_in = nn.Linear(self.in_dim, self.hidden_size)
        self.gru1 = nn.GRU(self.hidden_size, self.hidden_size, batch_first=True)
        self.gru2 = nn.GRU(self.hidden_size, self.hidden_size, batch_first=True)
        self.fc_out = nn.Linear(self.hidden_size, self.out_dim)

        self.register_buffer("input_mean", torch.zeros(self.in_dim, dtype=torch.float32))
        self.register_buffer("input_std", torch.ones(self.in_dim, dtype=torch.float32))

    def set_norm(self, mean: torch.Tensor, std: torch.Tensor) -> None:
        self.input_mean.copy_(mean.to(self.input_mean.device, dtype=torch.float32))
        safe_std = torch.clamp(std.to(self.input_std.device, dtype=torch.float32), min=1e-4)
        self.input_std.copy_(safe_std)

    def forward(
        self,
        raw_feats: torch.Tensor,
        h1: torch.Tensor | None = None,
        h2: torch.Tensor | None = None,
    ) -> Tuple[torch.Tensor, Tuple[torch.Tensor, torch.Tensor]]:
        x = (raw_feats - self.input_mean) / self.input_std
        x = torch.tanh(self.fc_in(x))
        x, h1_out = self.gru1(x, h1)
        x, h2_out = self.gru2(x, h2)
        m_band = torch.sigmoid(self.fc_out(x))
        return m_band, (h1_out, h2_out)

    def count_parameters(self) -> int:
        return sum(p.numel() for p in self.parameters())
