#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds libddnet.so, the DarwinDroid app's half of the guest's network link (ddnet.c, ddnet-android.c; avf/docs/reports/network-bridge.md)
# and the tablet's shared folder (ddfs.c, avf/docs/reports/tablet-files.md),
# with the NDK on the WSL host or a Mac, as avf/gpu/remote/build-app-lib.sh builds libddgpu.so. No other library: libandroid (android_res_nsend)
# and liblog come with the system.
#
#   bash avf/net/app/build-app-lib.sh [OUT]        -> OUT/arm64-v8a/libddnet.so (unstripped in OUT/symbols; default /opt/darwindroid/net-out)
#
# Environment overrides: DD_ROOT, ANDROID_NDK, ANDROID_API.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
DD_ROOT=${DD_ROOT:-/opt/darwindroid}
NDK=${ANDROID_NDK:-$DD_ROOT/android-ndk}
API=${ANDROID_API:-34}
TARGET=aarch64-linux-android
OUT=${1:-$DD_ROOT/net-out}; mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
die() { printf 'error: %s\n' "$*" >&2; exit 1; }
# The NDK's prebuilt host tools: linux-x86_64 on the WSL host, darwin-x86_64 (universal) on a Mac.
case "$(uname -s)" in Darwin) HOST_TAG=darwin-x86_64 ;; *) HOST_TAG=linux-x86_64 ;; esac
BIN=$NDK/toolchains/llvm/prebuilt/$HOST_TAG/bin
CLANG=$BIN/$TARGET$API-clang
[ -x "$CLANG" ] || die "$CLANG missing (ANDROID_NDK=$NDK, ANDROID_API=$API)"
mkdir -p "$OUT/symbols" "$OUT/arm64-v8a"

echo "== building libddnet.so"
"$CLANG" -shared -fPIC -O2 -g -std=gnu11 -Wall -Wextra -Werror -Wshadow -Wno-unused-parameter -I"$HERE" \
  -o "$OUT/symbols/libddnet.so" "$HERE/ddnet.c" "$HERE/ddnet-android.c" "$HERE/ddfs.c" \
  -landroid -llog -Wl,-soname,libddnet.so -Wl,-z,max-page-size=16384 -Wl,--no-undefined
"$BIN/llvm-strip" --strip-debug -o "$OUT/arm64-v8a/libddnet.so" "$OUT/symbols/libddnet.so"
soname=$("$BIN/llvm-readelf" -d "$OUT/arm64-v8a/libddnet.so" | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p')
[ "$soname" = libddnet.so ] || die "libddnet.so: SONAME is '$soname'"
for symbol in JNI_OnLoad Java_dev_darwindroid_app_NetBridge_serve Java_dev_darwindroid_app_NetBridge_setLink Java_dev_darwindroid_app_NetBridge_stopSession \
  Java_dev_darwindroid_app_NetBridge_setFilesAccess; do
  "$BIN/llvm-nm" -D --defined-only "$OUT/arm64-v8a/libddnet.so" | grep -q " T $symbol\$" || die "libddnet.so does not export $symbol"
done
echo "libddnet.so: $(wc -c < "$OUT/arm64-v8a/libddnet.so" | tr -d " ") bytes, NEEDED: $("$BIN/llvm-readelf" -d "$OUT/arm64-v8a/libddnet.so" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | tr '\n' ' ')"
echo "$OUT/arm64-v8a/libddnet.so"
