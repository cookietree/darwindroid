#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds ddnetd (ddnetd.c), the guest half of the network link (avf/docs/reports/network-bridge.md), on the WSL host: LLVM's
# clang for arm64e against the macOS SDK, -Werror, and the macOS-DroidVM workspace's scripts/apple-ld.py (linker-signed).
#
#   bash avf/net/guest/build-guest.sh [OUT]      -> OUT/guest/ddnetd (default $WS/out/avf-net)
#
# OUT/guest holds the one Mach-O and nothing else, so make-avf-boot.py --gpu-bundle OUT/guest puts its CDHash in the boot's trust
# cache (a non-Apple arm64e binary runs only as a platform binary); stage-ddnetd.py OUT/guest/ddnetd IMAGE installs it.
# Environment overrides: WS, LLVM.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
OUT=$(realpath -m "${1:-$WS/out/avf-net}")
cd "$WS"
sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
rm -rf "$OUT/guest" "$OUT/obj"
mkdir -p "$OUT/guest" "$OUT/obj"
"$LLVM/clang" -target arm64e-apple-macos14.0 -isysroot "$sdk" -std=c11 -O2 -Wall -Wextra -Werror -Wshadow \
  -c "$HERE/ddnetd.c" -o "$OUT/obj/ddnetd.o"
# apple-ld.py hands relative paths to Darling's ld as they are (from this directory) and takes absolute ones for the SDK only.
O=$(realpath --relative-to="$WS" "$OUT")
python3 scripts/apple-ld.py -execute -o "$O/guest/ddnetd" "$O/obj/ddnetd.o" \
  -framework SystemConfiguration -framework CoreFoundation -lSystem
[ "$(head -c 4 "$OUT/guest/ddnetd" | od -An -tx1 | tr -d ' ')" = cffaedfe ] || { echo "error: ddnetd is not a 64-bit Mach-O" >&2; exit 1; }
echo "$OUT/guest/ddnetd"
