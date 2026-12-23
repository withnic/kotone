"""4-band Linkwitz-Riley (LR4) ambient noise floor estimation shared with the C++ DSP engine.

The crossover frequencies and filter topology mirror ``plugin/src/dsp/noise_suppressor.cpp``
so that learned per-band noise floors align exactly inside the OBS plugin.

NumPy is used when available; a pure standard-library fallback produces matching results.
"""

from __future__ import annotations

import math
from collections.abc import Sequence

from .wav_io import HAS_NUMPY

if HAS_NUMPY:
    import numpy as np  # type: ignore

# ---- Shared constants (must match plugin/include/kotone/noise_suppressor.hpp) ----
NOISE_CROSSOVER_HZ: tuple[float, float, float] = (250.0, 1000.0, 3500.0)
NOISE_FLOOR_MIN_DBFS = -90.0
NOISE_FLOOR_MAX_DBFS = -20.0
_BUTTERWORTH_Q = 0.7071067811865476
_MIN_SILENCE_FRAMES = 10


def _lowpass_coeffs(sample_rate: float, cutoff_hz: float, q: float) -> tuple[float, ...]:
    f = max(20.0, min(cutoff_hz, sample_rate * 0.45))
    w0 = 2.0 * math.pi * f / sample_rate
    cw = math.cos(w0)
    alpha = math.sin(w0) / (2.0 * max(q, 0.1))
    a0 = 1.0 + alpha
    return (
        ((1.0 - cw) * 0.5) / a0,
        (1.0 - cw) / a0,
        ((1.0 - cw) * 0.5) / a0,
        (-2.0 * cw) / a0,
        (1.0 - alpha) / a0,
    )


def _highpass_coeffs(sample_rate: float, cutoff_hz: float, q: float) -> tuple[float, ...]:
    f = max(20.0, min(cutoff_hz, sample_rate * 0.45))
    w0 = 2.0 * math.pi * f / sample_rate
    cw = math.cos(w0)
    alpha = math.sin(w0) / (2.0 * max(q, 0.1))
    a0 = 1.0 + alpha
    return (
        ((1.0 + cw) * 0.5) / a0,
        (-(1.0 + cw)) / a0,
        ((1.0 + cw) * 0.5) / a0,
        (-2.0 * cw) / a0,
        (1.0 - alpha) / a0,
    )


def _allpass_coeffs(sample_rate: float, freq_hz: float, q: float) -> tuple[float, ...]:
    f = max(20.0, min(freq_hz, sample_rate * 0.45))
    w0 = 2.0 * math.pi * f / sample_rate
    cw = math.cos(w0)
    alpha = math.sin(w0) / (2.0 * max(q, 0.1))
    a0 = 1.0 + alpha
    return (
        (1.0 - alpha) / a0,
        (-2.0 * cw) / a0,
        (1.0 + alpha) / a0,
        (-2.0 * cw) / a0,
        (1.0 - alpha) / a0,
    )


def _biquad_filter_stdlib(x: Sequence[float], c: tuple[float, ...]) -> list[float]:
    b0, b1, b2, a1, a2 = c
    z1 = 0.0
    z2 = 0.0
    out = [0.0] * len(x)
    for i, xi in enumerate(x):
        y = b0 * xi + z1
        z1 = b1 * xi - a1 * y + z2
        z2 = b2 * xi - a2 * y
        out[i] = y
    return out


def _biquad_response(c: tuple[float, ...], z):
    b0, b1, b2, a1, a2 = c
    return (b0 + b1 * z + b2 * z * z) / (1.0 + a1 * z + a2 * z * z)


def _split_bands_numpy(samples: Sequence[float], sr: float) -> list:
    max_fc = sr * 0.4
    f0, f1, f2 = (max(20.0, min(f, max_fc)) for f in NOISE_CROSSOVER_HZ)
    lp = [_lowpass_coeffs(sr, f, _BUTTERWORTH_Q) for f in (f0, f1, f2)]
    hp = [_highpass_coeffs(sr, f, _BUTTERWORTH_Q) for f in (f0, f1, f2)]
    ap_low = _allpass_coeffs(sr, f2, _BUTTERWORTH_Q)
    ap_high = _allpass_coeffs(sr, f0, _BUTTERWORTH_Q)

    x = np.asarray(samples, dtype=np.float64)
    n = len(x)
    nfft = 1
    while nfft < n + 8192:
        nfft <<= 1
    spec = np.fft.rfft(x, n=nfft)
    z = np.exp(-1j * np.pi * np.arange(len(spec)) / (len(spec) - 1))

    h_low_half = (_biquad_response(lp[1], z) ** 2) * _biquad_response(ap_low, z)
    h_high_half = (_biquad_response(hp[1], z) ** 2) * _biquad_response(ap_high, z)

    h_bands = (
        h_low_half * (_biquad_response(lp[0], z) ** 2),
        h_low_half * (_biquad_response(hp[0], z) ** 2),
        h_high_half * (_biquad_response(lp[2], z) ** 2),
        h_high_half * (_biquad_response(hp[2], z) ** 2),
    )
    return [np.fft.irfft(spec * h, n=nfft)[:n] for h in h_bands]


def _split_bands_stdlib(samples: Sequence[float], sr: float) -> list[list[float]]:
    max_fc = sr * 0.4
    f0, f1, f2 = (max(20.0, min(f, max_fc)) for f in NOISE_CROSSOVER_HZ)
    lp = [_lowpass_coeffs(sr, f, _BUTTERWORTH_Q) for f in (f0, f1, f2)]
    hp = [_highpass_coeffs(sr, f, _BUTTERWORTH_Q) for f in (f0, f1, f2)]
    ap_low = _allpass_coeffs(sr, f2, _BUTTERWORTH_Q)
    ap_high = _allpass_coeffs(sr, f0, _BUTTERWORTH_Q)

    x = [float(v) for v in samples]
    low_half = _biquad_filter_stdlib(
        _biquad_filter_stdlib(_biquad_filter_stdlib(x, lp[1]), lp[1]), ap_low
    )
    high_half = _biquad_filter_stdlib(
        _biquad_filter_stdlib(_biquad_filter_stdlib(x, hp[1]), hp[1]), ap_high
    )
    b0 = _biquad_filter_stdlib(_biquad_filter_stdlib(low_half, lp[0]), lp[0])
    b1 = _biquad_filter_stdlib(_biquad_filter_stdlib(low_half, hp[0]), hp[0])
    b2 = _biquad_filter_stdlib(_biquad_filter_stdlib(high_half, lp[2]), lp[2])
    b3 = _biquad_filter_stdlib(_biquad_filter_stdlib(high_half, hp[2]), hp[2])
    return [b0, b1, b2, b3]


def _percentile(vals: Sequence[float], q: float) -> float:
    s = sorted(vals)
    if not s:
        return -60.0
    if len(s) == 1:
        return float(s[0])
    pos = max(0.0, min(1.0, q)) * (len(s) - 1)
    lo = int(math.floor(pos))
    hi = min(len(s) - 1, lo + 1)
    return float(s[lo]) + (float(s[hi]) - float(s[lo])) * (pos - lo)


def _clamp_floor(db: float) -> float:
    if not math.isfinite(db):
        return -60.0
    return max(NOISE_FLOOR_MIN_DBFS, min(NOISE_FLOOR_MAX_DBFS, db))


def analyze_noise_bands(
    samples: Sequence[float],
    sample_rate: int,
    *,
    hop_len: int,
    frame_len: int,
    num_frames: int,
    active_mask: Sequence[bool],
    use_numpy: bool = True,
) -> tuple[float, float, float, float]:
    """Estimate steady ambient noise floor (dBFS) in each of the 4 LR4 crossover bands.

    Uses the median of non-active (pause) frames when at least 10 pause frames are present;
    otherwise falls back to the 10th percentile across all frames.
    """
    if len(samples) == 0 or num_frames <= 0:
        return (-55.0, -58.0, -60.0, -62.0)

    sr = float(sample_rate)
    use_np = bool(use_numpy and HAS_NUMPY)

    if use_np:
        bands = _split_bands_numpy(samples, sr)
        starts = np.arange(num_frames) * hop_len
        idx = starts[:, None] + np.arange(frame_len)[None, :]
        silent_mask = ~np.asarray(active_mask[:num_frames], dtype=bool)
        use_silent = int(np.sum(silent_mask)) >= _MIN_SILENCE_FRAMES

        floors: list[float] = []
        for b in bands:
            frames = b[idx]
            rms = np.sqrt(np.mean(frames * frames, axis=1))
            db = 20.0 * np.log10(np.maximum(rms, 1e-12))
            if use_silent:
                val = float(np.percentile(db[silent_mask], 50))
            else:
                val = float(np.percentile(db, 10))
            floors.append(_clamp_floor(val))
        return (floors[0], floors[1], floors[2], floors[3])

    bands_list = _split_bands_stdlib(samples, sr)
    silent_indices = [i for i in range(num_frames) if not active_mask[i]]
    use_silent = len(silent_indices) >= _MIN_SILENCE_FRAMES
    inv_fl = 1.0 / float(frame_len)

    floors = []
    for b in bands_list:
        frame_dbs: list[float] = []
        target_indices = silent_indices if use_silent else range(num_frames)
        for fi in target_indices:
            s0 = fi * hop_len
            s1 = s0 + frame_len
            acc = 0.0
            for i in range(s0, s1):
                v = b[i]
                acc += v * v
            rms = math.sqrt(acc * inv_fl)
            frame_dbs.append(20.0 * math.log10(max(rms, 1e-12)))
        q = 0.50 if use_silent else 0.10
        floors.append(_clamp_floor(_percentile(frame_dbs, q)))
    return (floors[0], floors[1], floors[2], floors[3])
