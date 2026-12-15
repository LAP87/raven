"""Compile the N3 receiver checks in isolated directories. No device access."""
from pathlib import Path
import shutil
import subprocess
import sys

import pytest


CHECKS = Path(__file__).resolve().parents[1] / "n3"


@pytest.mark.parametrize("name", ["4chain", "cal_align", "display", "gain", "quad_asm", "record", "usb_loss"])
def test_n3_receiver(name):
    if name == "quad_asm":
        if not all(shutil.which(tool) for tool in ("clang", "llvm-objdump")):
            pytest.skip("requires clang and llvm-objdump on PATH")
    elif name in ("record", "usb_loss"):
        if sys.platform == "win32" or not shutil.which("cc"):
            pytest.skip("requires a POSIX host compiler")
    elif sys.platform != "darwin":
        pytest.importorskip("ziglang")
    subprocess.run([sys.executable, str(CHECKS / f"check_{name}.py")], check=True, timeout=180)
