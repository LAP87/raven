"""docs/PICTURE-PLAN.md: the noise-adaptive picture modes on a photo through the FM channel model
(raven_analog.picture_bench). Host-tested: synthetic channel, not a recording."""
import subprocess
import sys
from pathlib import Path

import numpy as np
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from raven_analog import neon_regress as nr
from raven_analog import picture_bench as pb


@pytest.fixture(scope="module")
def bench(tmp_path_factory):
    tmp = tmp_path_factory.mktemp("pq")
    exe = pb.build(tmp)
    rgb = pb.load_image(pb.IMAGE)
    bb = pb.ntsc(rgb)
    clean = tmp / "clean.fm8"
    nr.to_fm_s8(bb).view(np.uint8).tofile(clean)
    ref, _ = pb.decode(exe, clean, tmp / "ref.bin", "pq=0")
    tru = pb.truth(rgb)
    cal = pb.fit(tru, ref)
    inputs = {}
    for cnr in (40, 24, 16, 10):
        f = tmp / f"cnr{cnr}.fm8"
        nr.through_channel(bb, cnr, seed=7).view(np.uint8).tofile(f)
        inputs[cnr] = f
    return {"exe": exe, "tmp": tmp, "truth": tru, "cal": cal, "inputs": inputs}


def run(bench, cnr, *args):
    rows, stats = pb.decode(bench["exe"], bench["inputs"][cnr], bench["tmp"] / "dec.bin", *args)
    return rows, stats, pb.score_truth(bench["truth"], rows, bench["cal"])


def test_auto_is_never_worse_than_sharp_and_much_better_when_noisy(bench):
    gains = {}
    for cnr in (40, 24, 16, 10):
        _, _, (sy, sc) = run(bench, cnr, "pq=0")
        _, _, (ay, ac) = run(bench, cnr, "pq=1")
        assert ay >= sy - 0.1 and ac >= sc - 0.1, (cnr, sy, sc, ay, ac)
        gains[cnr] = (ay - sy, ac - sc)
    # measured 2026-12-13: +4.3 / +10.2 dB at 16 dB CNR, +5.4 / +7.6 dB at 10 dB
    assert gains[16][0] > 3.0 and gains[16][1] > 6.0, gains
    assert gains[10][0] > 4.0 and gains[10][1] > 5.0, gains


def test_the_meter_follows_the_noise_and_a_clean_signal_gets_nothing_extra(bench):
    snr, level = {}, {}
    for cnr in (40, 24, 16, 10):
        _, stats, _ = run(bench, cnr, "pq=1")
        last = stats[max(stats)]
        level[cnr], snr[cnr] = last[0], last[1]
    assert snr[40] > snr[24] > snr[16] > snr[10], snr
    assert level[40] == 0, level
    assert level[10] >= 250 and level[16] > level[24] > level[40], level


def test_rescue_is_grey_and_sharp_is_the_old_decoder(bench):
    rows, _, _ = run(bench, 16, "pq=2")
    assert all((u == 128).all() and (v == 128).all() for f, (y, u, v) in rows.items() if f[0] >= pb.SETTLE)
    # pq=0 is the harness default the goldens were recorded with: no argument, same pixels
    a, _, _ = run(bench, 16, "pq=0")
    b, _, _ = run(bench, 16)
    assert a.keys() == b.keys() and all((a[k][i] == b[k][i]).all() for k in a for i in range(3))


def test_auto_does_not_depend_on_how_the_stream_is_cut(bench):
    out = []
    for args in ([], ["split=5"], ["blk=4000"]):
        r = subprocess.run([str(bench["exe"]), f"in={bench['inputs'][16]}", "std=ntsc", "pq=1", *args],
                           capture_output=True, text=True, timeout=600)
        assert r.returncode == 0, r.stderr
        out.append([line.split(" nv12")[0] for line in r.stdout.splitlines() if line.startswith("field ")])
    assert out[0] == out[1] == out[2]
