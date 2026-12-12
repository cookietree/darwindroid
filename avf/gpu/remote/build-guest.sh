#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds the guest half of the remote GPU (phase 1a of avf/docs/reports/gpu-app-renderer.md) on the WSL host: LLVM's clang for
# arm64e against the macOS SDK and the macOS-DroidVM workspace's scripts/apple-ld.py (linker-signed). avf-gpu-probe links the remote bridge stub guest/nmb-remote.c, which speaks ddgpu-wire.h over AF_VSOCK to
# libddgpu.so in the DarwinDroid app, and carries the probe's own shaders (shaders/dd-probe.ll through llvm-as, never an Apple shader).
# The binary goes into a directory of its own so that make-avf-boot.py --gpu-bundle DIR puts its CDHash in the boot's trust cache;
# stage-guest.py copies it to the disk's /usr/local/bin.
#
#   bash avf/gpu/remote/build-guest.sh [OUT]       -> OUT/probe/avf-gpu-probe (default $WS/out/avf-gpu)
#
# The stub implements a subset of AdrenoMetal's bridge C ABI (bridge/NativeMetalObjects.h); the header comes from the source tree
# avf/gpu/nmb/build-android.sh fetched, AdrenoMetal-licensed. Environment overrides: AVF, WS, PINS (licensed only, as in
# build-android.sh), GPU_SRC, LLVM.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
AVF=${AVF:-$(cd "$HERE/../.." && pwd)}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
PINS=${PINS:-licensed}
GPU_SRC=${GPU_SRC:-/opt/darwindroid/gpu-src}
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
[ "$PINS" = licensed ] || { echo "error: PINS must be licensed (the only source set), not '$PINS'" >&2; exit 1; }
BRIDGE=$GPU_SRC/AdrenoMetal-licensed/bridge
[ -f "$BRIDGE/NativeMetalObjects.h" ] || { echo "error: $BRIDGE/NativeMetalObjects.h missing: run avf/gpu/nmb/build-android.sh first" >&2; exit 1; }
OUT=$(realpath -m "${1:-$WS/out/avf-gpu}")
R=$AVF/gpu/remote
cd "$WS"
sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
rm -rf "$OUT/probe"
mkdir -p "$OUT/probe" "$OUT/gen"
# llvm-as names the module after its input as given: a relative name keeps this host's paths out of the AIR.
(cd "$R/shaders" && "$LLVM/llvm-as" dd-probe.ll -o "$OUT/gen/dd-probe.air")
python3 "$R/air-header.py" "$OUT/gen/dd-probe.air" "$OUT/gen/dd-probe-air.h" dd_probe_air
for unit in guest/nmb-remote guest/avf-gpu-probe; do
  "$LLVM/clang" -target arm64e-apple-macos14.0 -isysroot "$sdk" -std=gnu11 -O2 -Wall -Wextra \
    -I"$BRIDGE" -I"$R" -I"$R/guest" -I"$OUT/gen" -c "$R/$unit.c" -o "$OUT/$(basename "$unit").o"
done
# apple-ld.py hands relative paths to Darling's ld as they are (from this directory) and takes absolute ones for the SDK only.
O=$(realpath --relative-to="$WS" "$OUT")
python3 scripts/apple-ld.py -execute -o "$O/probe/avf-gpu-probe" "$O/avf-gpu-probe.o" "$O/nmb-remote.o" -lSystem
echo "$OUT/probe/avf-gpu-probe"
