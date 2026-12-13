#!/usr/bin/env bash
# Build the Sparrow2 images. Thin wrapper; the builder is host/raven_analog/s2build.py
# (clang + lld, or Zig from `pip install ziglang`; works the same from Windows without bash):
#   build/rk_s2_hook_g3_1600_fm_quad.bin   the AP hook (QuadFusion, G3 1600)
#   build/rk_cp_fusion_g3_1600.bin         the CP image (the IQ8X4 combine)
# Addresses come from s2/profiles/<id>.json (g3_1600 by default). Another firmware, e.g. the
# N3 0900 CP image: python -m raven_analog.s2build cp-fusion --profile n3_0900
set -euo pipefail
cd "$(dirname "$0")/../host"
"${PYTHON:-python3}" -m raven_analog.s2build hook
"${PYTHON:-python3}" -m raven_analog.s2build cp-fusion
