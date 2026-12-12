"""Render the README's interface pictures with the goggles' own UI code.

    RAVEN_TG_DIR=../tinkerglass-raven python docs/readme/render.py

Builds ui_render.c with raven_ui.c and tinkerglass' tg_ui drawing code (zig cc), draws
each screen into a 1920x1080 ARGB canvas and lays it over feed.jpg, which stands in for
the analog picture on VIDEO0. Needs ziglang and Pillow.

feed.jpg: photo by michasager on Pixabay, free for use under the Pixabay Content License.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MOD = ROOT / "tinkerglass" / "twotoz_analog"
W, H = 1920, 1080
OUT_W = 1280
SCREENS = ["menu", "scan", "receiver", "grid", "diag", "topbar", "about"]


def main() -> int:
    tg = Path(os.environ.get("RAVEN_TG_DIR", ROOT.parent / "tinkerglass-raven")) / "device"
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "ui_render.exe"
        subprocess.run([sys.executable, "-m", "ziglang", "cc", "-O2",
                        f"-I{tg / 'lib' / 'ui'}", f"-I{tg / 'sdk'}", f"-I{MOD / 'ui'}", f"-I{MOD}",
                        "-o", str(exe), str(HERE / "ui_render.c"), str(tg / "lib" / "ui" / "draw.c"),
                        str(MOD / "ui" / "raven_ui.c")], check=True)
        feed = Image.open(HERE / "feed.jpg").convert("RGB").resize((W, H), Image.LANCZOS)
        for screen in SCREENS:
            raw = Path(tmp) / f"{screen}.argb"
            subprocess.run([str(exe), str(tg / "lib" / "ui" / "font"),
                            str(MOD / "assets" / "raven_logo.rgba"), screen, str(raw)], check=True)
            # canvas words are ARGB little-endian: bytes B, G, R, A
            ui = Image.frombytes("RGBA", (W, H), raw.read_bytes(), "raw", "BGRA")
            shot = Image.alpha_composite(feed.convert("RGBA"), ui).convert("RGB")
            shot = shot.resize((OUT_W, OUT_W * H // W), Image.LANCZOS)
            shot.save(HERE / f"{screen}.webp", quality=88, method=6)
            print("wrote", (HERE / f"{screen}.webp").relative_to(ROOT))
    return 0


if __name__ == "__main__":
    sys.exit(main())
