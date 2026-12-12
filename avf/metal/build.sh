#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build AVFSoftMetal.bundle (avf/metal/AVFSoftMetal.mm) on the WSL host, with macOS-DroidVM's toolchain: LLVM's clang for arm64e
# against the macOS SDK, and scripts/apple-ld.py (Darling's ld64 with TAPI, linker-signed: the CDHash make-avf-boot.py --gpu-bundle
# puts in the trust cache is the one of this build). IOGPUMetalDevice comes from overlay/metal/frameworks/IOGPU.framework's stub.
#
#   avf/metal/build.sh [OUT]          -> OUT/AVFSoftMetal.bundle (default $WS/out/avf-metal)
set -euo pipefail
AVF=${AVF:-$(cd "$(dirname "$0")/.." && pwd)}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
OUT=$(realpath -m "${1:-$WS/out/avf-metal}")
cd "$WS"
sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
B=$OUT/AVFSoftMetal.bundle/Contents
rm -rf "$OUT/AVFSoftMetal.bundle"
mkdir -p "$B/MacOS"
/usr/lib/llvm-21/bin/clang++ -target arm64e-apple-macos14.0 -isysroot "$sdk" -std=c++17 -fobjc-arc -O2 -Wall -c -x objective-c++ \
  "$AVF/metal/AVFSoftMetal.mm" -o "$OUT/AVFSoftMetal.o"
# apple-ld.py hands relative paths to Darling's ld as they are (from this directory) and takes absolute ones for the SDK only.
R=$(realpath --relative-to="$WS" "$OUT")
python3 scripts/apple-ld.py -bundle -o "$R/AVFSoftMetal.bundle/Contents/MacOS/AVFSoftMetal" "$R/AVFSoftMetal.o" \
  -framework Foundation -framework IOKit -framework IOSurface -framework IOGPU -lobjc -lSystem -lc++
python3 - "$B/Info.plist" <<'EOF'
import plistlib, sys
open(sys.argv[1], 'wb').write(plistlib.dumps(dict(
    CFBundleIdentifier='dev.darwindroid.AVFSoftMetal', CFBundleExecutable='AVFSoftMetal', CFBundlePackageType='BNDL',
    CFBundleName='AVFSoftMetal', CFBundleVersion='1', CFBundleShortVersionString='1', NSPrincipalClass='AVFSoftMetalDevice',
    CFBundleSupportedPlatforms=['MacOSX'], LSMinimumSystemVersion='14.0'), fmt=plistlib.FMT_XML))
EOF
echo "$OUT/AVFSoftMetal.bundle"
