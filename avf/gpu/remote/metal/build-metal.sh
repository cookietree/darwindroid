#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds phase 1b of the remote GPU (avf/docs/reports/gpu-app-renderer.md) on the WSL host, as avf/metal/build.sh builds AVFSoftMetal:
# LLVM's clang for arm64e against the macOS SDK and scripts/apple-ld.py (linker-signed).
#
#   AVFRemoteMetal.bundle  AdrenoMetal's Metal frontend (NativeBridgeMetalFrontend.mm from the pinned tree, MIT, compiled unchanged),
#                          metal/AVFRemoteMetal.mm (the entry points: the device for a program that asks the bundle, 1b, and the system
#                          device AVFSoftMetal hands to Metal for a process with a /var/db/AVFRemoteMetal.NAME flag, 1c, or on
#                          Resources/apps.txt, metal/apps.txt, with the boot argument avf-gpu-apps),
#                          guest/nmb-remote.c (the bridge calls that run in the app, over AF_VSOCK) and the stubs metal/gen-stubs.py
#                          writes for the rest of bridge/NativeMetalObjects.h
#   avf-metal-probe        the test tool (metal/avf-metal-probe.m), with shaders/dd-probe.ll in a metallib (metal/split-ll.py
#                          cuts it into one module per function, metal/metallib.py wraps them)
#   avf-ca-census          WS1a's census (metal/avf-ca-census.m): QuartzCore's CARenderer on the remote device, and what it lacked
#
#   bash avf/gpu/remote/metal/build-metal.sh [OUT]   -> OUT/metal/AVFRemoteMetal.bundle, OUT/metal/avf-metal-probe,
#                                                      OUT/metal/avf-ca-census (default $WS/out/avf-gpu), OUT/gen/nmb-calls.txt
#                                                      (which bridge calls are real)
#
# The Mach-O files are in OUT/metal and nothing else is, so make-avf-boot.py --gpu-bundle OUT/metal puts every CDHash in the boot's
# trust cache. stage-guest.py copies the tools to /usr/local/bin and the bundle to /Library/GPUBundles, where avf-metal-probe looks for
# it and where AVFSoftMetal loads it from (IOGPU looks there for MetalPluginName's bundle too, but no MetalPluginName names this one). The AdrenoMetal tree is the one
# avf/gpu/nmb/build-android.sh fetched, AdrenoMetal-licensed.
# Environment overrides: AVF, WS, PINS (licensed only, as in build-android.sh), GPU_SRC, LLVM.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
AVF=${AVF:-$(cd "$HERE/../../.." && pwd)}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
PINS=${PINS:-licensed}
GPU_SRC=${GPU_SRC:-/opt/darwindroid/gpu-src}
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
[ "$PINS" = licensed ] || { echo "error: PINS must be licensed (the only source set), not '$PINS'" >&2; exit 1; }
AM=$GPU_SRC/AdrenoMetal-licensed
for f in bridge/NativeMetalObjects.h NativeBridgeMetalFrontend.mm NativeBridgeMetalFrontend.h; do
  [ -f "$AM/$f" ] || { echo "error: $AM/$f missing: run avf/gpu/nmb/build-android.sh first" >&2; exit 1; }
done
OUT=$(realpath -m "${1:-$WS/out/avf-gpu}")
R=$AVF/gpu/remote
G=$OUT/gen
O=$OUT/obj-metal
cd "$WS"
sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
rm -rf "$OUT/metal" "$O"
mkdir -p "$OUT/metal" "$G" "$O"

# Our shaders in a metallib, one module per function (split-ll.py): llvm-as names a module after its input as given, so relative
# names keep this host's paths out.
FNS=(dd_probe_vertex:vertex dd_probe_fragment:fragment dd_probe_fill:kernel dd_probe_coverage:fragment dd_probe_cover:fragment)
python3 "$R/metal/split-ll.py" "$R/shaders/dd-probe.ll" "$G/split" "${FNS[@]%%:*}"
mods=()
for fn in "${FNS[@]}"; do
  (cd "$G/split" && "$LLVM/llvm-as" "${fn%%:*}.ll" -o "../${fn%%:*}.air")
  mods+=("$fn:$G/${fn%%:*}.air")
done
python3 "$R/metal/metallib.py" "$G/dd-probe.metallib" --air-version 2.6 --language-version 3.1 "${mods[@]}"
python3 "$R/air-header.py" "$G/dd-probe.metallib" "$G/dd-probe-metallib.h" dd_probe_metallib
python3 "$R/metal/gen-stubs.py" "$AM/bridge/NativeMetalObjects.h" "$G/nmb-stubs.cc" "$G/nmb-calls.txt" "$R/guest/nmb-remote.c"

T=(-target arm64e-apple-macos14.0 -isysroot "$sdk" -O2)
INC=(-I"$AM/bridge" -I"$AM" -I"$R" -I"$R/guest" -I"$G")
"$LLVM/clang" "${T[@]}" -std=gnu11 -Wall -Wextra "${INC[@]}" -c "$R/guest/nmb-remote.c" -o "$O/nmb-remote.o"
"$LLVM/clang++" "${T[@]}" -std=c++20 -Wall -Wextra "${INC[@]}" -c "$G/nmb-stubs.cc" -o "$O/nmb-stubs.o"
# Upstream's file as it is; its own warnings are not ours to fix here (-w).
"$LLVM/clang++" "${T[@]}" -std=c++20 -fobjc-arc -w "${INC[@]}" -x objective-c++ -c "$AM/NativeBridgeMetalFrontend.mm" -o "$O/frontend.o"
"$LLVM/clang++" "${T[@]}" -std=c++20 -fobjc-arc -Wall -Wextra "${INC[@]}" -x objective-c++ -c "$R/metal/AVFRemoteMetal.mm" -o "$O/entry.o"
"$LLVM/clang" "${T[@]}" -std=gnu11 -fobjc-arc -Wall -Wextra "${INC[@]}" -c "$R/metal/avf-metal-probe.m" -o "$O/avf-metal-probe.o"
"$LLVM/clang" "${T[@]}" -std=gnu11 -fobjc-arc -Wall -Wextra "${INC[@]}" -c "$R/metal/avf-ca-census.m" -o "$O/avf-ca-census.o"

# apple-ld.py hands relative paths to Darling's ld as they are (from this directory) and takes absolute ones for the SDK only.
RO=$(realpath --relative-to="$WS" "$O")
RM=$(realpath --relative-to="$WS" "$OUT/metal")
B=$OUT/metal/AVFRemoteMetal.bundle/Contents
mkdir -p "$B/MacOS"
python3 scripts/apple-ld.py -bundle -o "$RM/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" \
  "$RO/entry.o" "$RO/frontend.o" "$RO/nmb-stubs.o" "$RO/nmb-remote.o" \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -lobjc -lSystem -lc++
python3 - "$B/Info.plist" <<'EOF'
import plistlib, sys
open(sys.argv[1], 'wb').write(plistlib.dumps(dict(
    CFBundleIdentifier='dev.darwindroid.AVFRemoteMetal', CFBundleExecutable='AVFRemoteMetal', CFBundlePackageType='BNDL',
    CFBundleName='AVFRemoteMetal', CFBundleVersion='1', CFBundleShortVersionString='1',
    CFBundleSupportedPlatforms=['MacOSX'], LSMinimumSystemVersion='14.0'), fmt=plistlib.FMT_XML))
EOF
# The bundle carries AdrenoMetal's frontend (MIT): its licence goes with it.
mkdir -p "$B/Resources"
cp "$AM/LICENSE" "$B/Resources/AdrenoMetal-LICENSE"
am_rev=$(git -C "$AM" rev-parse HEAD 2>/dev/null || echo unknown)
printf '%s\n' "AVFRemoteMetal.bundle contains NativeBridgeMetalFrontend.mm of AdrenoMetal $am_rev (MIT, text in" \
  "AdrenoMetal-LICENSE), compiled unchanged, the same tree's IOGPUMetalDeviceShim.h (BSD-2-Clause-Patent), and DarwinDroid's own" \
  "avf/gpu/remote files (BSD-2-Clause-Patent)." > "$B/Resources/NOTICE.txt"
# The apps' list (metal/apps.txt): with avf-gpu-apps, the processes that get this device (AVFSoftMetal and AVFRemoteMetal read it).
cp "$R/metal/apps.txt" "$B/Resources/apps.txt"
python3 scripts/apple-ld.py -execute -o "$RM/avf-metal-probe" "$RO/avf-metal-probe.o" -framework Foundation -framework Metal \
  -framework QuartzCore -framework IOSurface -framework AppKit -framework CoreGraphics -lobjc -lSystem
python3 scripts/apple-ld.py -execute -o "$RM/avf-ca-census" "$RO/avf-ca-census.o" \
  -framework Foundation -framework Metal -framework QuartzCore -framework CoreGraphics -lobjc -lSystem
rm -rf "$O"
echo "metal: $(head -1 "$G/nmb-calls.txt" | sed 's/^# //')"
echo "$OUT/metal/AVFRemoteMetal.bundle"
echo "$OUT/metal/avf-metal-probe"
echo "$OUT/metal/avf-ca-census"
