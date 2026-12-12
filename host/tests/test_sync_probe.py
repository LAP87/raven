"""device/rk_sync_probe.h: the band scan's video check (line rhythm in a 4 ms FM capture)."""
from __future__ import annotations

import ctypes
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
import pytest

ROOT = Path(__file__).resolve().parents[2]
RATE = 15_360_000
N = 61_440   # 4 ms, what the daemon captures


@pytest.fixture(scope="module")
def probe():
    with tempfile.TemporaryDirectory(prefix="rk_sp_", ignore_cleanup_errors=True) as td:
        shim = Path(td) / "sp.c"
        shim.write_text(
            '#include "rk_sync_probe.h"\n'
            "static float work[RK_SP_MAX];\n"
            "int probe(const int16_t *raw, unsigned n, unsigned lane, int *out) {\n"
            "  struct rk_sync_score s; int r = rk_sync_probe(raw, n, lane, work, &s);\n"
            "  out[0] = s.line_pm; out[1] = s.off_pm; out[2] = s.score_pm; out[3] = s.lag; return r;\n"
            "}\n", encoding="utf-8")
        dll = Path(td) / "sp.dll"
        subprocess.run([sys.executable, "-m", "ziglang", "cc", "-shared", "-O2",
                        f"-I{ROOT / 'device'}", "-o", str(dll), str(shim)], check=True)
        lib = ctypes.CDLL(str(dll))

        def run(iq_a: np.ndarray, iq_b: np.ndarray | None = None, lane: int = 0):
            rec = np.zeros((len(iq_a), 4), dtype=np.int16)
            rec[:, 0], rec[:, 1] = iq_a.real, iq_a.imag
            if iq_b is not None:
                rec[:, 2], rec[:, 3] = iq_b.real, iq_b.imag
            out = (ctypes.c_int * 4)()
            buf = np.ascontiguousarray(rec)
            r = lib.probe(buf.ctypes.data_as(ctypes.c_void_p), len(iq_a), lane, out)
            return r, list(out)
        yield run


def cvbs(line_us: float, rng: np.random.Generator, n: int = N) -> np.ndarray:
    """Composite video in IRE: sync -40, blanking 0, a changing picture 7.5..100."""
    t = np.arange(n) / RATE * 1e6
    pos = t % line_us
    line = (t // line_us).astype(int)
    pic = 50 + 40 * np.sin(2 * np.pi * pos / line_us * 3 + line * 0.07)
    pic += rng.normal(0, 5, n).cumsum() % 30 - 15   # texture
    v = np.where(pos < 4.7, -40.0, np.where(pos < 10.5, 0.0, np.clip(pic, 7.5, 100)))
    return v


def fm(video: np.ndarray, amp: float, rng: np.random.Generator, snr_db: float, offset_hz: float = 0.0):
    dev = 8e6 / 140.0          # Hz per IRE: ~8 MHz over sync tip to peak white
    f = offset_hz + (video - 30) * dev
    phase = 2 * np.pi * np.cumsum(f) / RATE
    noise_amp = amp / (10 ** (snr_db / 20))
    z = amp * np.exp(1j * phase) + noise_amp / np.sqrt(2) * (rng.normal(size=len(f)) + 1j * rng.normal(size=len(f)))
    return np.round(z)


def noise(amp: float, rng: np.random.Generator) -> np.ndarray:
    return np.round(amp / np.sqrt(2) * (rng.normal(size=N) + 1j * rng.normal(size=N)))


def test_video_scores_high_and_noise_or_a_bare_carrier_low(probe):
    rng = np.random.default_rng(1)
    ntsc = probe(fm(cvbs(63.556, rng), 2000, rng, 25))
    pal = probe(fm(cvbs(64.0, rng), 2000, rng, 25))
    weak = probe(fm(cvbs(63.556, rng), 300, rng, 6))
    hiss = probe(noise(300, rng))
    t = np.arange(N) / RATE
    carrier = probe(np.round(2000 * np.exp(2j * np.pi * 1.3e6 * t)) + noise(100, rng))
    for r, _ in (ntsc, pal, weak, hiss, carrier):
        assert r == 0
    assert ntsc[1][3] in range(243, 246) and pal[1][3] in range(245, 248)   # NTSC 244.0, PAL 245.8
    for _, s in (ntsc, pal, weak):
        assert s[2] >= 250, s
    for _, s in (hiss, carrier):
        assert s[2] < 80, s


def test_the_second_antenna_lane_and_a_silent_lane(probe):
    rng = np.random.default_rng(2)
    video = fm(cvbs(63.556, rng), 1500, rng, 20)
    r, s = probe(np.zeros(N, dtype=complex), video, lane=1)
    assert r == 0 and s[2] >= 250
    r, _ = probe(video, np.zeros(N, dtype=complex), lane=1)
    assert r == -1
