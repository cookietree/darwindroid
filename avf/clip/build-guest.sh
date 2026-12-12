#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds ddclipd (guest/ddclipd.m), the guest's end of the shared clipboard (avf/docs/reports/clipboard.md), on the WSL host the way
# avf/audio/build-guest.sh builds the sound: LLVM's clang for arm64e against the macOS SDK, -Werror, and scripts/apple-ld.py
# (linker-signed).
#
#   bash avf/clip/build-guest.sh [OUT]       -> OUT/guest/ddclipd (default $WS/out/avf-clip)
#
# OUT/guest holds the one Mach-O and nothing else, so make-avf-boot.py --gpu-bundle OUT/guest puts its CDHash in the boot's trust
# cache (a non-Apple arm64e binary runs only as a platform binary); stage-guest.py OUT/guest IMAGE installs it with its LaunchDaemon.
# The port is not built in: stage-guest.py --port writes it into the LaunchDaemon (default 5410, the app's "clip" extra).
# Environment overrides: AVF, WS, LLVM.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
AVF=${AVF:-$(cd "$HERE/.." && pwd)}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
OUT=$(realpath -m "${1:-$WS/out/avf-clip}")
C=$AVF/clip
cd "$WS"
sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
rm -rf "$OUT/guest" "$OUT/obj"
mkdir -p "$OUT/guest" "$OUT/obj"
"$LLVM/clang" -target arm64e-apple-macos14.0 -isysroot "$sdk" -std=gnu11 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -c "$C/guest/ddclipd.m" -o "$OUT/obj/ddclipd.o"
# apple-ld.py hands relative paths to Darling's ld as they are (from this directory) and takes absolute ones for the SDK only.
O=$(realpath --relative-to="$WS" "$OUT")
python3 scripts/apple-ld.py -execute -o "$O/guest/ddclipd" "$O/obj/ddclipd.o" \
  -framework AppKit -framework Foundation -lobjc -lSystem
[ "$(head -c 4 "$OUT/guest/ddclipd" | od -An -tx1 | tr -d ' ')" = cffaedfe ] || { echo "error: ddclipd is not a 64-bit Mach-O" >&2; exit 1; }
echo "$OUT/guest: ddclipd"
