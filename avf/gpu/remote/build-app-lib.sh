#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds libddgpu.so, the DarwinDroid app's remote GPU server (app/ddgpu.c, phase 1a of avf/docs/reports/gpu-app-renderer.md), on the WSL
# host or a Mac for aarch64-linux-android against a libnmb.so that avf/gpu/nmb/build-android.sh built. build-android.sh runs this at its end;
# run it alone to rebuild only the server after editing ddgpu.c (seconds, where libnmb.so takes minutes).
#
#   bash avf/gpu/remote/build-app-lib.sh [OUT]           -> OUT/arm64-v8a/libddgpu.so (unstripped in OUT/symbols)
#
# OUT defaults as in build-android.sh, /opt/darwindroid/gpu-out-licensed, and must hold arm64-v8a/libnmb.so. The bridge header comes from
# the same source tree build-android.sh patched ($GPU_SRC/AdrenoMetal-licensed). Environment overrides: PINS (licensed only, as in
# build-android.sh), DD_ROOT, GPU_SRC, ANDROID_NDK, ANDROID_API.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PINS=${PINS:-licensed}
DD_ROOT=${DD_ROOT:-/opt/darwindroid}
SRC=${GPU_SRC:-$DD_ROOT/gpu-src}
NDK=${ANDROID_NDK:-$DD_ROOT/android-ndk}
API=${ANDROID_API:-34}
TARGET=aarch64-linux-android
die() { printf 'error: %s\n' "$*" >&2; exit 1; }
[ "$PINS" = licensed ] || die "PINS must be licensed (the only source set), not '$PINS'"
OUT=${1:-$DD_ROOT/gpu-out-licensed}; mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
AM=$SRC/AdrenoMetal-licensed
# The NDK's prebuilt host tools: linux-x86_64 on the WSL host, darwin-x86_64 (universal) on a Mac.
case "$(uname -s)" in Darwin) HOST_TAG=darwin-x86_64 ;; *) HOST_TAG=linux-x86_64 ;; esac
BIN=$NDK/toolchains/llvm/prebuilt/$HOST_TAG/bin
CLANG=$BIN/$TARGET$API-clang
[ -x "$CLANG" ] || die "$CLANG missing (ANDROID_NDK=$NDK, ANDROID_API=$API)"
[ -f "$AM/bridge/NativeMetalObjects.h" ] || die "$AM/bridge/NativeMetalObjects.h missing: run avf/gpu/nmb/build-android.sh first"
[ -f "$OUT/arm64-v8a/libnmb.so" ] || die "$OUT/arm64-v8a/libnmb.so missing: run avf/gpu/nmb/build-android.sh first"
mkdir -p "$OUT/symbols"

echo "== building libddgpu.so (PINS=$PINS)"
# libandroid: ANativeWindow for the debug overlay. The Turnip hook setters of libnmb.so are never called. libm: the extended-range
# conversion tables (ddgpu-xr.h, gp42).
"$CLANG" -shared -fPIC -O2 -g -std=gnu11 -Wall -Wextra -I"$AM/bridge" -I"$HERE" \
  -o "$OUT/symbols/libddgpu.so" "$HERE/app/ddgpu.c" \
  -L"$OUT/arm64-v8a" -lnmb -landroid -llog -lm -Wl,-soname,libddgpu.so -Wl,-z,max-page-size=16384 -Wl,--no-undefined
"$BIN/llvm-strip" --strip-debug -o "$OUT/arm64-v8a/libddgpu.so" "$OUT/symbols/libddgpu.so"
soname=$("$BIN/llvm-readelf" -d "$OUT/arm64-v8a/libddgpu.so" | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p')
[ "$soname" = libddgpu.so ] || die "libddgpu.so: SONAME is '$soname'"
for symbol in Java_dev_darwindroid_app_RemoteGpu_serve Java_dev_darwindroid_app_RemoteGpu_setSurface Java_dev_darwindroid_app_RemoteGpu_displaySize \
    Java_dev_darwindroid_app_RemoteGpu_snapDisplay; do
  "$BIN/llvm-nm" -D --defined-only "$OUT/arm64-v8a/libddgpu.so" | grep -q " T $symbol\$" || die "libddgpu.so does not export $symbol"
done
echo "libddgpu.so: $(wc -c < "$OUT/arm64-v8a/libddgpu.so" | tr -d " ") bytes, NEEDED: $("$BIN/llvm-readelf" -d "$OUT/arm64-v8a/libddgpu.so" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | tr '\n' ' ')"
