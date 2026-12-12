#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds the guest's battery daemon (avf/docs/reports/battery.md) on the WSL host, as avf/audio/build-guest.sh builds the sound: LLVM's
# clang for arm64e against the macOS SDK, -Werror, and scripts/apple-ld.py (linker-signed).
#
#   bash avf/power/build-guest.sh [OUT]       -> OUT/guest/ddpowerd (default $WS/out/avf-power)
#
# OUT/guest holds that one Mach-O file and nothing else, so make-avf-boot.py --gpu-bundle OUT/guest puts its CDHash in the boot's trust
# cache; stage-guest.py OUT/guest/ddpowerd IMAGE installs it on the Data volume. Environment overrides: AVF, WS, LLVM.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
AVF=${AVF:-$(cd "$HERE/.." && pwd)}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
OUT=$(realpath -m "${1:-$WS/out/avf-power}")
A=$AVF/power
cd "$WS"
sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
rm -rf "$OUT/guest" "$OUT/obj"
mkdir -p "$OUT/guest" "$OUT/obj"
"$LLVM/clang" -target arm64e-apple-macos14.0 -isysroot "$sdk" -std=c11 -O2 -Wall -Wextra -Werror -fvisibility=hidden -I"$A" \
  -c "$A/guest/ddpowerd.c" -o "$OUT/obj/ddpowerd.o"
# apple-ld.py hands relative paths to Darling's ld as they are (from this directory) and takes absolute ones for the SDK only.
O=$(realpath --relative-to="$WS" "$OUT")
python3 scripts/apple-ld.py -execute -o "$O/guest/ddpowerd" "$O/obj/ddpowerd.o" -framework IOKit -framework CoreFoundation -lSystem
[ "$(head -c 4 "$OUT/guest/ddpowerd" | od -An -tx1 | tr -d ' ')" = cffaedfe ] || { echo "error: ddpowerd is not a 64-bit Mach-O" >&2; exit 1; }
echo "$OUT/guest: ddpowerd"
