#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of the remote GPU's protocol, no tablet and no GPU: builds the guest half (nmb-remote.c + avf-gpu-probe.c) and the app half
# (app/ddgpu.c) for this machine, joins them over TCP loopback instead of vsock, and runs every probe test against mock-nmb.c, a CPU
# stand-in for libnmb.so that runs the probe's own two shaders. A pass means the wire format, flow control, object lifetimes, the
# buffer copies both ways, readback, hashes and the present path agree end to end; it says nothing about the real GPU.
#
#   bash avf/gpu/remote/test/run-host-test.sh [probe options, e.g. -t ckrubp -n 50 -f 30]
#
# Needs clang, llvm-as (LLVM, any recent version), python3, and the bridge header NativeMetalObjects.h: BRIDGE=dir, else
# $GPU_SRC/AdrenoMetal-licensed/bridge, else $GPU_SRC/AdrenoMetal/bridge (GPU_SRC defaults to /opt/darwindroid/gpu-src). Runs on macOS,
# since the guest code is written for XNU (getprogname, BSD socket addresses). Output in $OUT (default a temporary directory). SAN adds
# compiler flags to every build, e.g. SAN='-fsanitize=address,undefined' (as run-metal-host-test.sh takes them).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
R=$(cd "$HERE/.." && pwd)
GPU_SRC=${GPU_SRC:-/opt/darwindroid/gpu-src}
if [ -z "${BRIDGE:-}" ]; then
  for d in "$GPU_SRC/AdrenoMetal-licensed/bridge" "$GPU_SRC/AdrenoMetal/bridge"; do [ -f "$d/NativeMetalObjects.h" ] && BRIDGE=$d && break; done
fi
[ -f "${BRIDGE:-}/NativeMetalObjects.h" ] || { echo "run-host-test: set BRIDGE to a directory with NativeMetalObjects.h" >&2; exit 1; }
CC=${CC:-clang}
if [ -z "${LLVM_AS:-}" ]; then
  for f in "$(command -v llvm-as || true)" /opt/homebrew/opt/llvm/bin/llvm-as /usr/lib/llvm-*/bin/llvm-as; do [ -x "$f" ] && LLVM_AS=$f; done
fi
[ -x "$LLVM_AS" ] || { echo "run-host-test: llvm-as not found (set LLVM_AS)" >&2; exit 1; }
OUT=${OUT:-$(mktemp -d "${TMPDIR:-/tmp}/ddgpu-host.XXXXXX")}
mkdir -p "$OUT/gen"
PORT=${PORT:-$((20000 + RANDOM % 20000))}

"$LLVM_AS" "$R/shaders/dd-probe.ll" -o "$OUT/gen/dd-probe.air"
python3 "$R/air-header.py" "$OUT/gen/dd-probe.air" "$OUT/gen/dd-probe-air.h" dd_probe_air
FLAGS=(-std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -I"$BRIDGE" -I"$R" ${SAN:-})
"$CC" "${FLAGS[@]}" -DDDGPU_TCP -I"$R/guest" -I"$OUT/gen" -o "$OUT/avf-gpu-probe" "$R/guest/avf-gpu-probe.c" "$R/guest/nmb-remote.c"
"$CC" "${FLAGS[@]}" -I"$HERE/stub" -o "$OUT/host-serve" "$HERE/host-serve.c" "$R/app/ddgpu.c" "$HERE/mock-nmb.c" -lm

echo "run-host-test: port $PORT, output in $OUT"
"$OUT/host-serve" "$PORT" > "$OUT/server.txt" 2> "$OUT/server-log.txt" &
server=$!
status=0
"$OUT/avf-gpu-probe" -p "$PORT" -T 30 "$@" 2>&1 | tee "$OUT/probe.txt" || status=$?
wait "$server" || status=$?
cat "$OUT/server.txt"
grep -q 'avf-gpu-probe: PASS' "$OUT/probe.txt" || status=1
# WS1 part 9: the app's read speeds (test w's 1 MiB buffer) and its write-back line at the session's end
case "${*:-}" in
  *-t*) ;;
  *) grep -q 'read speed: buffer' "$OUT/server-log.txt" && grep -q 'write-backs this session: .* missed 0 bytes' "$OUT/server-log.txt" ||
       { echo "run-host-test: the app's log has no read speed or write-back line (or a write-back missed)"; status=1; } ;;
esac
# gp45, test f (not in the probe's default set): pipelines with linked functions reach the mock libnmb with their lists, by name
# (mock-nmb.c, log_linked), then draw and fill; too many linked functions and tessellation are refused in the guest
case "${*:-}" in
  *-t*) ;;
  *) "$OUT/host-serve" "$PORT" > "$OUT/server-f.txt" 2> "$OUT/server-log-f.txt" &
     server=$!
     linked=0
     "$OUT/avf-gpu-probe" -p "$PORT" -T 30 -t f > "$OUT/probe-f.txt" 2>&1 || linked=$?
     wait "$server" || linked=$?
     grep 'linked\|refused\|avf-gpu-probe: \(PASS\|FAIL\)' "$OUT/probe-f.txt" | cut -c1-250 | sed 's/^/f: /'
     for line in 'avf-gpu-probe: linked compute pipeline: max threads 1024, execution width 32' \
       'avf-gpu-probe: render 1280x800 (clear + triangle): status 4' 'avf-gpu-probe: compute 65536 words + blit copy: status 4' \
       "avf-gpu-probe: 4097 linked functions refused: nmb-remote: 4097 linked functions (at most 4096)" \
       'avf-gpu-probe: tessellation refused: nmb-remote: tessellation is not forwarded yet' 'avf-gpu-probe: PASS'; do
       grep -q -- "$line" "$OUT/probe-f.txt" || { echo "run-host-test: f: no line with: $line"; linked=1; }
     done
     grep -qx 'mock-nmb: render pipeline linked functions: \[\] \[dd_probe_fill\] \[dd_probe_vertex dd_probe_fill\] \[dd_probe_fragment\]' \
         "$OUT/server-log-f.txt" &&
       grep -qx 'mock-nmb: compute pipeline linked functions: \[dd_probe_vertex\] \[dd_probe_fragment dd_probe_vertex\]' "$OUT/server-log-f.txt" &&
       grep -q 'render pipeline [0-9]*: made, .* (linked functions: vertex 0 + 1 private, fragment 2 + 1 private)' "$OUT/server-log-f.txt" &&
       grep -q 'compute pipeline [0-9]*: made, .* (linked functions: 1 + 2 private)' "$OUT/server-log-f.txt" ||
       { echo "run-host-test: f: the app or the mock libnmb did not get the linked functions as the probe gave them"; linked=1; }
     if [ "$linked" = 0 ]; then echo "run-host-test: f ok"; else echo "run-host-test: f FAILED (output in $OUT)"; status=1; fi ;;
esac
[ "$status" = 0 ] && echo "run-host-test: PASS" || { echo "run-host-test: FAIL (server log $OUT/server-log.txt)"; exit 1; }
