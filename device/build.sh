#!/usr/bin/env bash
# Build rk_analogd (static, freestanding aarch64) with clang + lld.
set -euo pipefail
cd "$(dirname "$0")"
OUT="${OUT:-../build}"
mkdir -p "$OUT"
OD=../third_party/opendji/sdr
CC="${CC:-clang}"
FLAGS=(--target=aarch64-linux-gnu -mcpu=cortex-a53 -O2 -Wall -Wextra -fno-math-errno -fno-stack-protector
       -ffreestanding -fno-builtin -mno-outline-atomics -nostdlib -static -fuse-ld=lld
       -Wl,--build-id=none -Wl,-z,max-page-size=4096)

"$CC" "${FLAGS[@]}" -I"$OD" -I../s2 -o "$OUT/rk_analogd" rk_analogd.c rk_cvbs_demod.c
echo "built $OUT/rk_analogd ($(stat -c%s "$OUT/rk_analogd") bytes)"
