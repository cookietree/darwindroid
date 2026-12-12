#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of the shared clipboard (avf/docs/reports/clipboard.md) on a Mac, without the tablet:
#
#   1. ddclipd built for this Mac (-DDDCLIP_TCP: TCP on 127.0.0.1 instead of vsock) on a named pasteboard of its own (-b), so the
#      clipboard of whoever runs the test is never touched, against the app's ClipPeer (ClipPeerTest.java): text and pictures both
#      ways, no echo, both formats in one clip, sensitive and transient clips, a copied file, the size limit both ways, 16 MiB each
#      way at the same time, a clip copied while nobody was connected, a connection that replaces another, bad input.
#   2. Nothing that was copied appears in ddclipd's log (every test text carries a marker).
#   3. ddclipd's CPU time while a session idles for IDLE seconds (default 20).
#   4. ddclipd compiled for arm64e with -Werror against this Mac's SDK (the WSL build, build-guest.sh, links it), and the
#      LaunchDaemon's plist checked.
#
#   bash avf/clip/test/run-host-test.sh
#
# Needs clang (Xcode or the Command Line Tools), python3 and a JDK (JAVA_HOME, default Homebrew's openjdk@21). Output in $OUT (default
# a temporary directory).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
C=$(cd "$HERE/.." && pwd)
APP=$(cd "$C/../app/src" && pwd)
export JAVA_HOME=${JAVA_HOME:-/opt/homebrew/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home}
CC=${CC:-clang}
OUT=${OUT:-$(mktemp -d "${TMPDIR:-/tmp}/ddclip-host.XXXXXX")}
mkdir -p "$OUT/classes"
PORT=${PORT:-$((20000 + RANDOM % 20000))}
IDLE=${IDLE:-20}
BOARD=dev.darwindroid.clip-test.$$
SDK=$(xcrun --show-sdk-path)
FLAGS=(-std=gnu11 -fobjc-arc -O2 -g -Wall -Wextra -Werror ${SAN:-})
echo "run-host-test: output in $OUT, port $PORT, pasteboard $BOARD"
status=0

"$CC" "${FLAGS[@]}" -DDDCLIP_TCP -o "$OUT/ddclipd" "$C/guest/ddclipd.m" -framework AppKit -framework Foundation
"$CC" "${FLAGS[@]}" -o "$OUT/pbtool" "$HERE/pbtool.m" -framework AppKit -framework Foundation
"$JAVA_HOME/bin/javac" -d "$OUT/classes" -Xlint:all -Werror "$APP/dev/darwindroid/app/ClipPeer.java" "$HERE/ClipPeerTest.java"

"$OUT/ddclipd" -p "$PORT" -b "$BOARD" 2> "$OUT/ddclipd.txt" &
daemon=$!
trap '{ kill $daemon && wait $daemon; } 2> /dev/null || true; "$OUT/pbtool" "$BOARD" release || true' EXIT
for _ in $(seq 100); do   # a sanitizer build takes a while to start
  grep -q "waiting for the app" "$OUT/ddclipd.txt" && break
  sleep 0.1
done

# 1. the scenarios
"$JAVA_HOME/bin/java" -Xmx512m -cp "$OUT/classes" dev.darwindroid.app.ClipPeerTest "$PORT" "$OUT/pbtool" "$BOARD" "$OUT" || status=1

# 2. the log has lengths only
echo "---- ddclipd's log"
cat "$OUT/ddclipd.txt"
if grep -q "runtime error\|Sanitizer" "$OUT/ddclipd.txt"; then
  echo "run-host-test: FAIL: a sanitizer report in ddclipd's log" >&2
  status=1
fi
if grep -q "UXCMARK" "$OUT/ddclipd.txt"; then
  echo "run-host-test: FAIL: clipboard content in ddclipd's log" >&2
  status=1
fi

# 3. idle cost: one session that says HELLO and then nothing
cpu() { ps -o time= -p "$daemon" | awk -F: '{ s = 0; for (i = 1; i <= NF; i++) s = s * 60 + $i; printf "%.2f", s }'; }
python3 - "$PORT" "$IDLE" <<'PY' &
import socket, struct, sys, time
s = socket.create_connection(('127.0.0.1', int(sys.argv[1])))
s.recv(32)
s.sendall(struct.pack('<4sIII4I', b'UXCh', 16, 0, 0, 1, 0, 16 << 20, 6))
time.sleep(float(sys.argv[2]) + 2)
PY
idle=$!
sleep 1
before=$(cpu)
sleep "$IDLE"
after=$(cpu)
wait "$idle"
echo "run-host-test: idle session, $IDLE s: ddclipd used $(echo "$after - $before" | bc -l) s of CPU ($before -> $after)"

# 4. the guest's build, compiled only (WSL links it), and the LaunchDaemon
"$CC" -target arm64e-apple-macos14.0 -isysroot "$SDK" -std=gnu11 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -c "$C/guest/ddclipd.m" -o "$OUT/ddclipd-arm64e.o" || status=1
python3 "$C/stage-guest.py" --print-job > "$OUT/dev.darwindroid.ddclipd.plist"
plutil -lint "$OUT/dev.darwindroid.ddclipd.plist" || status=1

echo "run-host-test: $([ $status = 0 ] && echo PASS || echo FAIL)"
exit $status
