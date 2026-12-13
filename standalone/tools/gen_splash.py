"""Render RAVEN's start screen for raven-splash: runtime/core/assets/raven_splash.nv12.

    python standalone/tools/gen_splash.py

Draws the "splash" screen of docs/readme/ui_render.c (raven_ui.c's message card, the same
code the goggles run) over RAVEN's home background, scales it to 960x540 (raven-splash shows
it 2x) and writes NV12 with the BT.709 limited-range matrix the analog view uses on VIDEO0.
Needs ziglang, numpy and Pillow; the output is committed, so the build needs none of them.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
RT = ROOT / "standalone" / "runtime"
MOD = ROOT / "tinkerglass" / "twotoz_analog"
OUT = RT / "core" / "assets" / "raven_splash.nv12"
W, H = 1920, 1080


def nv12(img: Image.Image) -> bytes:
    a = np.asarray(img.convert("RGB"), dtype=np.float32)
    r, g, b = a[..., 0], a[..., 1], a[..., 2]
    y = 16 + (0.2126 * r + 0.7152 * g + 0.0722 * b) * 219 / 255
    u = 128 + (-0.1146 * r - 0.3854 * g + 0.5 * b) * 224 / 255
    v = 128 + (0.5 * r - 0.4542 * g - 0.0458 * b) * 224 / 255
    h, w = y.shape
    sub = lambda c: c.reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3))
    uv = np.stack([sub(u), sub(v)], axis=-1).reshape(h // 2, w)
    clip = lambda c: np.clip(np.rint(c), 0, 255).astype(np.uint8)
    return clip(y).tobytes() + clip(uv).tobytes()


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "ui_render.exe"
        subprocess.run([sys.executable, "-m", "ziglang", "cc", "-O2",
                        f"-I{RT / 'lib' / 'ui'}", f"-I{RT / 'sdk'}", f"-I{MOD / 'ui'}", f"-I{MOD}",
                        "-o", str(exe), str(ROOT / "docs" / "readme" / "ui_render.c"),
                        str(RT / "lib" / "ui" / "draw.c"), str(MOD / "ui" / "raven_ui.c")], check=True)
        raw = Path(tmp) / "splash.argb"
        subprocess.run([str(exe), str(RT / "lib" / "ui" / "font"), str(MOD / "assets" / "raven_logo.rgba"),
                        "splash", str(raw)], check=True)
        ui = Image.frombytes("RGBA", (W, H), raw.read_bytes(), "raw", "BGRA")
    bg = Image.open(RT / "core" / "assets" / "raven_background.jpg").convert("RGBA").resize((W, H), Image.LANCZOS)
    shot = Image.alpha_composite(bg, ui).convert("RGB").resize((W // 2, H // 2), Image.LANCZOS)
    data = nv12(shot)
    assert len(data) == (W // 2) * (H // 2) * 3 // 2
    OUT.write_bytes(data)
    shot.save(Path(tempfile.gettempdir()) / "raven_splash_preview.png")
    print("wrote", OUT.relative_to(ROOT), len(data), "bytes; preview", Path(tempfile.gettempdir()) / "raven_splash_preview.png")
    return 0


if __name__ == "__main__":
    sys.exit(main())
