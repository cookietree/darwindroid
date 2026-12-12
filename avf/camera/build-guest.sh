#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds the guest's camera (avf/docs/reports/camera.md) on the WSL host, as avf/clip/build-guest.sh builds the clipboard: LLVM's clang
# for arm64e against the macOS SDK, -Werror, and scripts/apple-ld.py (linker-signed).
#
#   DarwinDroidCamera.systemextension   guest/DarwinDroidCamera.m, the camera extension launchd starts for CoreMediaIO ("Tablet Camera")
#   ddcam-ctl                  guest/ddcam-ctl.m, lists the cameras and grabs frames from the console shell
#
#   bash avf/camera/build-guest.sh [OUT]       -> OUT/guest/{DarwinDroidCamera.systemextension,ddcam-ctl} (default $WS/out/avf-camera)
#
# The extension's executable is signed again by sign-entitlements.py: CoreMediaIO wants an entitlement the linker cannot give.
# OUT/guest holds the two Mach-O files and nothing else of ours that is executable, so make-avf-boot.py --gpu-bundle OUT/guest puts
# both CDHashes in the boot's trust cache (after this script: signing changes the hash); stage-guest.py OUT/guest IMAGE copies them
# to the Data volume. Environment overrides: AVF, WS, LLVM.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
AVF=${AVF:-$(cd "$HERE/.." && pwd)}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
OUT=$(realpath -m "${1:-$WS/out/avf-camera}")
C=$AVF/camera
cd "$WS"
sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
rm -rf "$OUT/guest" "$OUT/obj"
B=$OUT/guest/DarwinDroidCamera.systemextension/Contents
mkdir -p "$B/MacOS" "$OUT/obj"
for unit in DarwinDroidCamera ddcam-ctl; do
  "$LLVM/clang" -target arm64e-apple-macos14.0 -isysroot "$sdk" -std=gnu11 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -c "$C/guest/$unit.m" -o "$OUT/obj/$unit.o"
done
# apple-ld.py hands relative paths to Darling's ld as they are (from this directory) and takes absolute ones for the SDK only.
O=$(realpath --relative-to="$WS" "$OUT")
python3 scripts/apple-ld.py -execute -o "$O/guest/DarwinDroidCamera.systemextension/Contents/MacOS/DarwinDroidCamera" "$O/obj/DarwinDroidCamera.o" \
  -framework CoreMediaIO -framework CoreMedia -framework CoreVideo -framework Foundation -framework CoreFoundation -lobjc -lSystem
python3 scripts/apple-ld.py -execute -o "$O/guest/ddcam-ctl" "$O/obj/ddcam-ctl.o" \
  -framework AVFoundation -framework CoreMediaIO -framework CoreMedia -framework CoreVideo -framework Foundation \
  -framework CoreFoundation -lobjc -lSystem
for f in DarwinDroidCamera.systemextension/Contents/MacOS/DarwinDroidCamera ddcam-ctl; do
  [ "$(head -c 4 "$OUT/guest/$f" | od -An -tx1 | tr -d ' ')" = cffaedfe ] || { echo "error: $f is not a 64-bit Mach-O" >&2; exit 1; }
done
python3 "$C/bundle-plist.py" "$B/Info.plist"
python3 "$C/sign-entitlements.py" --identifier dev.darwindroid.camera --bundle "$C/guest/DarwinDroidCamera.entitlements" "$B/MacOS/DarwinDroidCamera"
echo "$OUT/guest: DarwinDroidCamera.systemextension ddcam-ctl"
