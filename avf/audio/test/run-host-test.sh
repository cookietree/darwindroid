#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of the guest's sound (avf/docs/reports/audio-bluetooth.md) on a Mac, without root, coreaudiod or the tablet:
#
#   1. guest/ddaudio-ring.h and guest/ddaudio-mic.h: ring-test.c, single-threaded edge cases and two threads for two seconds each
#      (under ThreadSanitizer), and the microphone's buffer in simulated time (clock drift, arrival jitter, a stalling app).
#   2. AudioPeerTest offline: the app's jitter buffer in simulated time (clock drift, arrival jitter, gaps, overflow, STOP), and the
#      microphone's records against a guest with and without the microphone.
#   3. The plug-in built for this Mac (-DDDAUDIO_TCP: TCP on 127.0.0.1 instead of vsock) as DarwinDroidAudio.driver, loaded by hal-harness.c
#      the way coreaudiod's driver host loads it, against the app's AudioPeer (AudioPeerTest live): direct, then through
#      ddaudio-relay (the plug-in forced into its sandbox fallback; the relay starts two seconds late, so the plug-in's retry runs too),
#      then direct against an app from before the microphone (old: output as ever, input silent). Output and input run together.
#   4. The guest's parts compiled for arm64e with -Werror against this Mac's SDK (the WSL build, build-guest.sh, links them).
#
#   bash avf/audio/test/run-host-test.sh
#
# Needs clang (Xcode or the Command Line Tools), python3 and a JDK (JAVA_HOME, default Homebrew's openjdk@21). Output in $OUT (default
# a temporary directory). SAN adds compiler flags to the plug-in and harness builds, e.g. SAN='-fsanitize=address,undefined'.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
A=$(cd "$HERE/.." && pwd)
APP=$(cd "$A/../app/src" && pwd)
export JAVA_HOME=${JAVA_HOME:-/opt/homebrew/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home}
CC=${CC:-clang}
OUT=${OUT:-$(mktemp -d "${TMPDIR:-/tmp}/ddaudio-host.XXXXXX")}
mkdir -p "$OUT/classes"
BASE=${PORT:-$((20000 + RANDOM % 20000))}
SDK=$(xcrun --show-sdk-path)
FLAGS=(-std=c11 -O2 -g -Wall -Wextra -Werror -pthread ${SAN:-})
echo "run-host-test: output in $OUT, ports $BASE..$((BASE + 3))"
status=0

# 1. the ring
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=thread -o "$OUT/ring-test" "$HERE/ring-test.c"
"$OUT/ring-test" || status=1

# 2. the jitter buffer
"$JAVA_HOME/bin/javac" -d "$OUT/classes" -Xlint:all -Werror "$APP/dev/darwindroid/app/AudioPeer.java" "$HERE/AudioPeerTest.java"
"$JAVA_HOME/bin/java" -cp "$OUT/classes" dev.darwindroid.app.AudioPeerTest offline || status=1

# 3. plug-in, harness, relay, app side
D=$OUT/DarwinDroidAudio.driver/Contents
mkdir -p "$D/MacOS"
"$CC" "${FLAGS[@]}" -DDDAUDIO_TCP -fvisibility=hidden -bundle -o "$D/MacOS/DarwinDroidAudio" "$A/guest/DarwinDroidAudio.c" \
  -framework CoreFoundation
python3 "$A/driver-plist.py" "$D/Info.plist"
exports=$(nm -gU "$D/MacOS/DarwinDroidAudio" | awk '{print $3}' | tr '\n' ' ')
echo "run-host-test: DarwinDroidAudio exports: $exports"
case "$exports" in *_DarwinDroidAudio_Create*) ;; *) echo "run-host-test: the factory is not exported" >&2; status=1 ;; esac
"$CC" "${FLAGS[@]}" -o "$OUT/hal-harness" "$HERE/hal-harness.c" -framework CoreFoundation
"$CC" "${FLAGS[@]}" -DDDAUDIO_TCP -o "$OUT/ddaudio-relay" "$A/guest/ddaudio-relay.c"

run_live() {   # MODE APP_PORT [relay ports]
  local mode=$1 app_port=$2 harness relay= result=0
  HARNESS_OLD_APP=$([ "$mode" = old ] && echo 1 || echo 0) "$OUT/hal-harness" "$OUT/DarwinDroidAudio.driver" > "$OUT/harness-$mode.txt" 2>&1 &
  harness=$!
  if [ "$mode" = relay ]; then
    sleep 2
    "$OUT/ddaudio-relay" -p $((BASE + 1)) -v "$app_port" > "$OUT/relay.txt" 2>&1 &
    relay=$!
  fi
  "$JAVA_HOME/bin/java" -cp "$OUT/classes" dev.darwindroid.app.AudioPeerTest live "$app_port" "$mode" > "$OUT/app-$mode.txt" 2>&1 || result=1
  wait "$harness" || result=1
  [ -z "$relay" ] || { kill "$relay" 2> /dev/null; wait "$relay" 2> /dev/null || true; }
  echo "---- $mode: harness (and the plug-in's log lines)"
  cat "$OUT/harness-$mode.txt"
  [ -z "$relay" ] || { echo "---- $mode: relay"; cat "$OUT/relay.txt"; }
  echo "---- $mode: app side"
  cat "$OUT/app-$mode.txt"
  return $result
}
DDAUDIO_TEST_PORT=$BASE run_live direct "$BASE" || status=1
DDAUDIO_TEST_PORT=$BASE DDAUDIO_TEST_FORCE_RELAY=1 DDAUDIO_TEST_RELAY_PORT=$((BASE + 1)) run_live relay $((BASE + 2)) || status=1
DDAUDIO_TEST_PORT=$((BASE + 3)) run_live old $((BASE + 3)) || status=1

# 4. the guest's build, compiled only (WSL links it)
for f in DarwinDroidAudio.c ddaudio-relay.c ddaudio-ctl.c; do
  "$CC" -target arm64e-apple-macos14.0 -isysroot "$SDK" -std=c11 -O2 -Wall -Wextra -Werror -fvisibility=hidden \
    -c "$A/guest/$f" -o "$OUT/${f%.c}-arm64e.o" || status=1
done
echo "run-host-test: arm64e objects: $(cd "$OUT" && ls *-arm64e.o | tr '\n' ' ')"

echo "run-host-test: $([ $status = 0 ] && echo PASS || echo FAIL)"
exit $status
