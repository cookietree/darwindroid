#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of the guest's camera (avf/docs/reports/camera.md) on a Mac, without the tablet, root or CoreMediaIO's daemons:
#
#   1. The extension built for this Mac (-DDDCAM_TCP: TCP on 127.0.0.1 instead of vsock; -n: stdin and stdout stand for the Mac
#      apps) against the app's CameraPeer (CameraPeerTest.java): the packing of camera planes into NV12, hello, OPEN and CLOSE, the
#      statuses, frames into pixel buffers and sample buffers, dark frames, refused frames, a connection that replaces another, bad
#      input, and the speed of both ends on loopback.
#   2. sign-entitlements.py: its signature verified by codesign, its DER entitlements compared with codesign's for the same plist,
#      and a process signed by it (with an entitlement any Mac allows) run and asked what CoreMediaIO asks of an extension
#      (seccheck.c).
#   3. The guest's parts compiled for arm64e with -Werror against this Mac's SDK (the WSL build, build-guest.sh, links them), and
#      the launchd job and the bundle's Info.plist checked.
#
#   bash avf/camera/test/run-host-test.sh
#
# Needs clang (Xcode or the Command Line Tools), python3 and a JDK (JAVA_HOME, default Homebrew's openjdk@21). Output in $OUT (default
# a temporary directory). SAN adds compiler flags to the extension's host build, e.g. SAN='-fsanitize=address,undefined'.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
C=$(cd "$HERE/.." && pwd)
APP=$(cd "$C/../app/src" && pwd)
export JAVA_HOME=${JAVA_HOME:-/opt/homebrew/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home}
CC=${CC:-clang}
OUT=${OUT:-$(mktemp -d "${TMPDIR:-/tmp}/ddcam-host.XXXXXX")}
mkdir -p "$OUT/classes"
PORT=${PORT:-$((20000 + RANDOM % 20000))}
SDK=$(xcrun --show-sdk-path)
FLAGS=(-std=gnu11 -fobjc-arc -O2 -g -Wall -Wextra -Werror)
FRAMEWORKS=(-framework CoreMediaIO -framework CoreMedia -framework CoreVideo -framework Foundation)
echo "run-host-test: output in $OUT, port $PORT"
status=0

# 1. the wire and the extension's frame path
"$CC" "${FLAGS[@]}" ${SAN:-} -DDDCAM_TCP -o "$OUT/DarwinDroidCamera" "$C/guest/DarwinDroidCamera.m" "${FRAMEWORKS[@]}"
"$JAVA_HOME/bin/javac" -d "$OUT/classes" -Xlint:all -Werror "$APP/dev/darwindroid/app/CameraPeer.java" "$HERE/CameraPeerTest.java"
"$JAVA_HOME/bin/java" -cp "$OUT/classes" dev.darwindroid.app.CameraPeerTest "$PORT" "$OUT/DarwinDroidCamera" 2> "$OUT/ddcam.txt" || status=1
echo "---- DarwinDroidCamera's log (the last lines)"
tail -n 12 "$OUT/ddcam.txt"
if grep -q "runtime error\|Sanitizer" "$OUT/ddcam.txt"; then
  echo "run-host-test: FAIL: a sanitizer report in DarwinDroidCamera's log" >&2
  status=1
fi

# 2. the signature with entitlements
B=$OUT/Signed.systemextension/Contents
mkdir -p "$B/MacOS"
python3 "$C/bundle-plist.py" "$B/Info.plist"
plutil -lint "$B/Info.plist" || status=1
"$CC" "${FLAGS[@]}" -DDDCAM_TCP -o "$OUT/plain" "$C/guest/DarwinDroidCamera.m" "${FRAMEWORKS[@]}"   # its .dSYM stays out of the bundle
for copy in "$B/MacOS/DarwinDroidCamera" "$OUT/by-codesign" "$OUT/private"; do cp "$OUT/plain" "$copy"; done
# The real entitlements: this Mac would not run the file (they are Apple's private ones), but codesign can judge the signature.
ours=$(python3 "$C/sign-entitlements.py" --identifier dev.darwindroid.camera "$C/guest/DarwinDroidCamera.entitlements" "$OUT/private" | sed 's/.*CDHash //')
codesign -v "$OUT/private" || { echo "run-host-test: FAIL: codesign rejects sign-entitlements.py's signature" >&2; status=1; }
codesign -f -s - --entitlements "$C/guest/DarwinDroidCamera.entitlements" "$OUT/by-codesign" 2> /dev/null
if cmp -s <(codesign -d --entitlements - --der "$OUT/private" 2> /dev/null) <(codesign -d --entitlements - --der "$OUT/by-codesign" 2> /dev/null); then
  echo "run-host-test: the DER entitlements are codesign's, byte for byte"
else
  echo "run-host-test: FAIL: the DER entitlements differ from codesign's" >&2
  status=1
fi
[ "$(codesign -dvvv "$OUT/private" 2>&1 | sed -n 's/^CDHash=//p')" = "$ours" ] ||
  { echo "run-host-test: FAIL: the CDHash printed is not the one codesign computes" >&2; status=1; }
# An entitlement any Mac allows, in the bundle with its Info.plist and empty resource list sealed: the kernel runs it and the Security framework finds it.
cat > "$OUT/test.entitlements" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict><key>com.apple.security.get-task-allow</key><true/></dict></plist>
PLIST
python3 "$C/sign-entitlements.py" --identifier dev.darwindroid.camera --bundle "$OUT/test.entitlements" "$B/MacOS/DarwinDroidCamera"
codesign -v --strict "$OUT/Signed.systemextension" || { echo "run-host-test: FAIL: codesign rejects the signed bundle" >&2; status=1; }
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -o "$OUT/seccheck" "$HERE/seccheck.c" -framework Security -framework CoreFoundation
sleep 5 | "$B/MacOS/DarwinDroidCamera" -n -p $((PORT + 1)) 2> /dev/null &
signed=$!
sleep 1
"$OUT/seccheck" "$signed" com.apple.security.get-task-allow || status=1
wait "$signed" || { echo "run-host-test: FAIL: the signed extension did not run to its end" >&2; status=1; }

# 3. the guest's build, compiled only (WSL links it), and the launchd job
for unit in DarwinDroidCamera ddcam-ctl; do
  "$CC" -target arm64e-apple-macos14.0 -isysroot "$SDK" -std=gnu11 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -c "$C/guest/$unit.m" -o "$OUT/$unit-arm64e.o" || status=1
done
python3 "$C/stage-guest.py" --print-job > "$OUT/dev.darwindroid.camera.plist"
plutil -lint "$OUT/dev.darwindroid.camera.plist" || status=1
plutil -lint "$C/guest/DarwinDroidCamera.entitlements" || status=1

echo "run-host-test: $([ $status = 0 ] && echo PASS || echo FAIL)"
exit $status
