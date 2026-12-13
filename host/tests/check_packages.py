# SPDX-License-Identifier: AGPL-3.0-or-later
"""CI integration check. Run with the Android NDK and the receiver toolchain."""
import hashlib
import json
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from raven_analog import standalone as sa  # noqa: E402


def main(out: Path) -> None:
    def check(profile):
        path = sa.check_profile(out / "checks", profile)
        return json.loads(path.read_text(encoding="utf-8"))["images"]

    g3 = check("g3_1600")
    n3 = check("n3_0900")
    assert set(n3) == set(sa.image_names("n3_0900"))
    assert len({image["sha256"] for image in [*g3.values(), *n3.values()]}) == 4

    # Rebuild G3 after N3. Compare the shipped bytes to the first, isolated build.
    pkg = sa.build(out, profile="g3_1600")
    entry = json.loads(pkg.entry.read_text(encoding="utf-8"))
    assert pkg.zip.name == entry["id"] + "-standalone.zip"
    assert pkg.entry.stem == entry["id"] and entry["id"].endswith("-g3_1600")
    assert sa.target("g3_1600").items() <= entry.items()
    assert hashlib.sha256(pkg.zip.read_bytes()).hexdigest() == entry["standalone"]["sha256"]
    root = f"files/{sa.mod_root(sa.MOD)}"
    with zipfile.ZipFile(pkg.zip) as archive:
        binaries = sorted(p for p in archive.namelist() if p.endswith(".bin"))
        assert binaries == sorted(f"{root}/assets/{name}" for name in g3)
        for path in binaries:
            assert hashlib.sha256(archive.read(path)).hexdigest() == g3[Path(path).name]["sha256"]
        viewer = archive.read(f"{root}/bin/analog_view")
        assert b"/dev/raven-analog" in viewer
        assert b"/data/raven/run/raven-analog" not in viewer


if __name__ == "__main__":
    main(sa.REPO / "build")
