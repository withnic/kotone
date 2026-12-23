"""Tests for 4-band LR4 ambient noise floor estimation and profile output."""

from __future__ import annotations

import json
import math
import random
import subprocess
from pathlib import Path

import pytest

from conftest import synthesize_voice, write_wav_file
from kotone_profiler.analyzer import analyze_audio
from kotone_profiler.optimizer import optimize_profile
from kotone_profiler.wav_io import HAS_NUMPY, load_wav_mono

SR = 48000
REPO_ROOT = Path(__file__).resolve().parents[2]


def _add_hum_and_ac(samples: list[float], *, hum_amp: float, ac_amp: float, seed: int = 17):
    rng = random.Random(seed)
    out = list(samples)
    for i in range(len(out)):
        t = i / float(SR)
        hum = hum_amp * (
            math.sin(2.0 * math.pi * 120.0 * t) + 0.6 * math.sin(2.0 * math.pi * 240.0 * t)
        )
        ac = ac_amp * rng.uniform(-1.0, 1.0)
        out[i] += hum + ac
    return out


def test_noise_band_floors_detect_pc_hum_and_ac(tmp_path: Path) -> None:
    base = synthesize_voice(sample_rate=SR, voiced_sec=6.0, silence_sec=2.0, seed=1)
    noisy = _add_hum_and_ac(base, hum_amp=0.015, ac_amp=0.002)
    wav = write_wav_file(tmp_path / "hum_ac.wav", [noisy], sample_rate=SR)

    analysis = analyze_audio(load_wav_mono(wav))
    floors = analysis.noise_band_floors_dbfs
    assert floors is not None
    assert len(floors) == 4
    # Band 0 (<= 250 Hz) should clearly sit above the higher bands due to strong 120/240 Hz hum
    assert floors[0] > floors[2] + 6.0
    assert floors[0] > floors[3] + 6.0
    for f in floors:
        assert -90.0 <= f <= -20.0

    profile = optimize_profile(analysis, profile_name="エアコンPC対策", preset="clear_broadcast")
    assert profile["schema_version"] == "1.2.0"
    ns = profile["dsp_params"]["noise_suppressor"]
    assert ns["enabled"] is True
    assert ns["adaptive"] is True
    assert len(ns["band_floor_dbfs"]) == 4
    assert profile["ui_overrides"]["noise_suppression_amount_percent"] == 100.0


def test_noise_bands_stdlib_fallback_matches_numpy(tmp_path: Path) -> None:
    if not HAS_NUMPY:
        pytest.skip("NumPy not installed: parity check needs both paths")
    base = synthesize_voice(sample_rate=SR, voiced_sec=6.0, silence_sec=1.5, seed=3)
    noisy = _add_hum_and_ac(base, hum_amp=0.010, ac_amp=0.004)
    wav = write_wav_file(tmp_path / "parity.wav", [noisy], sample_rate=SR)

    res_np = analyze_audio(load_wav_mono(wav, use_numpy=True), use_numpy=True)
    res_py = analyze_audio(load_wav_mono(wav, use_numpy=False), use_numpy=False)
    assert res_np.noise_band_floors_dbfs is not None
    assert res_py.noise_band_floors_dbfs is not None
    for f_np, f_py in zip(
        res_np.noise_band_floors_dbfs, res_py.noise_band_floors_dbfs, strict=True
    ):
        assert f_np == pytest.approx(f_py, abs=0.5)


def test_noise_profile_passes_cpp_verify(tmp_path: Path) -> None:
    exe_candidates = [
        REPO_ROOT / "build" / "kotone_tests.exe",
        REPO_ROOT / "build" / "kotone_tests",
        REPO_ROOT / "build" / "Release" / "kotone_tests.exe",
    ]
    exe = next((p for p in exe_candidates if p.is_file()), None)
    if exe is None:
        pytest.skip("kotone_tests binary not built")

    base = synthesize_voice(sample_rate=SR, voiced_sec=6.0, silence_sec=1.5, seed=5)
    noisy = _add_hum_and_ac(base, hum_amp=0.012, ac_amp=0.005)
    wav = write_wav_file(tmp_path / "verify.wav", [noisy], sample_rate=SR)
    analysis = analyze_audio(load_wav_mono(wav))
    profile = optimize_profile(analysis, profile_name="ノイズ除去検証", preset="clear_broadcast")
    out_json = tmp_path / "noise_profile.json"
    out_json.write_text(json.dumps(profile, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    proc = subprocess.run(
        [str(exe), "--verify-profile", str(out_json)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=False,
    )
    assert proc.returncode == 0, proc.stderr or proc.stdout
    assert "[VERIFY PASS]" in proc.stdout
