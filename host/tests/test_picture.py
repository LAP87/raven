"""Exercise the actual VIDEO0 row filters without Android display dependencies."""
import shutil
import subprocess
import sys
from pathlib import Path


def test_picture(tmp_path):
    root = Path(__file__).resolve().parents[2]
    exe = tmp_path / ("picture.exe" if sys.platform == "win32" else "picture")
    compiler = [sys.executable, "-m", "ziglang", "cc", "-O3", "-UNDEBUG",
                "-Wall", "-Wextra", "-Werror", "-I", root / "tinkerglass/twotoz_analog",
                Path(__file__).with_name("picture.c"), "-lm"]
    subprocess.run([*compiler, "-o", exe], check=True)
    subprocess.run([exe], check=True)
    if qemu := shutil.which("qemu-aarch64"):
        arm = tmp_path / "picture-arm"
        subprocess.run([*compiler, "-target", "aarch64-linux-musl", "-static", "-o", arm], check=True)
        subprocess.run([qemu, arm], check=True)
