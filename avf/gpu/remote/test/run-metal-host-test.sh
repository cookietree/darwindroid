#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of phase 1b on a Mac, no tablet and no GPU: builds AVFRemoteMetal.bundle as metal/build-metal.sh does (AdrenoMetal's
# NativeBridgeMetalFrontend.mm unchanged, metal/AVFRemoteMetal.mm, guest/nmb-remote.c and the stubs metal/gen-stubs.py writes), but for
# this Mac and over TCP loopback instead of vsock, and runs metal/avf-metal-probe through it against the app half (app/ddgpu.c) on
# mock-nmb.c, the CPU stand-in for libnmb.so that runs the probe's own shaders. The frontend's device subclasses this Mac's _MTLDevice
# as it will the guest's. A pass means the Metal frontend reaches the remote bridge and back for everything the probe does (library from
# a metallib, pipelines, texture, command buffers and their handlers, encoders, buffers, getBytes, present) and that the bridge calls
# it makes on the way are real ones; it says nothing about the real GPU.
#
#   bash avf/gpu/remote/test/run-metal-host-test.sh [probe options, e.g. -t crkxp -f 30]
#
# It runs the probe twice: with the bundle's own device (phase 1b), then with -S, the device AVFSoftMetal hands to Metal in phase 1c
# (AVFRemoteMetalSystemDevice, with AVF_REMOTE_METAL_FLAG naming a flag file that holds the port). -s itself needs the guest: this
# Mac's Metal has its own GPU. Then -S -t vl (gp40): a texture view the app refuses, and a CAMetalLayer's drawables. Then -S -t e
# (gp42): a CAMetalLayer in BGR10_XR_sRGB and BGRA10_XR_sRGB, its surfaces in Metal's codes through the app's RGBA16Float stand-ins.
# Then -S -t f (gp45): render and compute pipelines with linked functions, as Weather's VFX scene makes them. Then -S -t R (gp50): the
# window test's drawables with a CARenderer of the probe's own as their compositor. Then -S -t y (gp47):
# video frames, textures over a decoder's two-plane surfaces converted from YCbCr in the app, and the old path twice (ycbcr=0 in the
# app, an app before gp47); gp49: the same with the CPU's read of a YCbCr texture refused (as the tablet's bridge refuses it), and the
# mock converting wrongly two ways, which the probe must catch. Then -S -t F (task 12): fences, on and the old path twice (fences=0 in
# the app, an app before gp47).
# Then the census of WS1a (metal/avf-ca-census.m), on this Mac's GPU and on the remote device. Then
# WindowServer milestone 1, step 1 (AVFRemoteMetalWindowServer's dry run, through test/ws-dry.c): off without avf-gpu-ws, no app (the
# fallback), the app (connect, ping, clear and read back), and the crash guard's leftover file. Then step 2 (avf-gpu-ws=1): no app
# (the gate fails in time, nil), the app (the gate passes, a device with a port; the session then ends and the watchdog ends the
# process, leaving the reason in the guard), the next start finding that guard, and a trial that runs out. Then WS2 part 1
# (avf-gpu-ws=2, the display shown by the app): test/ws-frames.m draws frames into 'CA Framebuffer' surfaces and a capture surface,
# and (WS2 part 4) frames in pieces as CoreAnimation commits a long one, whose first pieces the app must not show, and (gp46) a burst
# of frames, whose rate the app says in a line once a pause has ended it, and (gp48) frames in flight, SkyLight's commit and
# waitUntilScheduled with the presentation sent before the command buffer is done, on and the old path four ways, and (gp49)
# QuartzCore's detached layers off in every case, switched on while it runs and from the start. Then WS2 part 5:
# the screen off from the start (the display's frame written to a file with no surface, then shown at once), gp38's WindowServer
# restart (killed mid-frame, a second at once, each session on a device of its own), and the default without a flag, and off. Then
# the apps' Metal device: app processes (probes named in an apps' list) on a pool of ports next to WindowServer, the pool full, and a
# second WindowServer refused the display. Then gp46's surface hand-off (avf-metal-probe -t H and -t h, two processes on the pool):
# on, then the old path four ways (the consumer's switch off, the producer's, handoff=0 in the app's ddgpu-trace.txt, an app before
# gp46).
#
# Needs Xcode's clang, llvm-as (LLVM, any recent version), python3, and the pinned AdrenoMetal tree (its bridge/NativeMetalObjects.h and
# NativeBridgeMetalFrontend.mm): AM=dir, else $GPU_SRC/AdrenoMetal-licensed (GPU_SRC defaults to /opt/darwindroid/gpu-src). Output in $OUT
# (default a temporary directory). SAN adds compiler flags to every unit and link, e.g. SAN='-fsanitize=address,undefined'.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
R=$(cd "$HERE/.." && pwd)
GPU_SRC=${GPU_SRC:-/opt/darwindroid/gpu-src}
AM=${AM:-$GPU_SRC/AdrenoMetal-licensed}
[ -f "$AM/bridge/NativeMetalObjects.h" ] && [ -f "$AM/NativeBridgeMetalFrontend.mm" ] ||
  { echo "run-metal-host-test: set AM to the AdrenoMetal tree (bridge/NativeMetalObjects.h, NativeBridgeMetalFrontend.mm)" >&2; exit 1; }
if [ -z "${LLVM_AS:-}" ]; then
  for f in "$(command -v llvm-as || true)" /opt/homebrew/opt/llvm/bin/llvm-as /usr/local/opt/llvm/bin/llvm-as; do [ -x "$f" ] && LLVM_AS=$f; done
fi
[ -x "${LLVM_AS:-}" ] || { echo "run-metal-host-test: llvm-as not found (set LLVM_AS)" >&2; exit 1; }
OUT=${OUT:-$(mktemp -d "${TMPDIR:-/tmp}/ddgpu-metal-host.XXXXXX")}
G=$OUT/gen
mkdir -p "$G" "$OUT/obj"
PORT=${PORT:-$((20000 + RANDOM % 20000))}

FNS=(dd_probe_vertex:vertex dd_probe_fragment:fragment dd_probe_fill:kernel dd_probe_coverage:fragment dd_probe_cover:fragment)
python3 "$R/metal/split-ll.py" "$R/shaders/dd-probe.ll" "$G/split" "${FNS[@]%%:*}"
mods=()
for fn in "${FNS[@]}"; do
  (cd "$G/split" && "$LLVM_AS" "${fn%%:*}.ll" -o "../${fn%%:*}.air")
  mods+=("$fn:$G/${fn%%:*}.air")
done
python3 "$R/metal/metallib.py" "$G/dd-probe.metallib" --air-version 2.6 --language-version 3.1 "${mods[@]}"
python3 "$R/air-header.py" "$G/dd-probe.metallib" "$G/dd-probe-metallib.h" dd_probe_metallib
python3 "$R/metal/gen-stubs.py" "$AM/bridge/NativeMetalObjects.h" "$G/nmb-stubs.cc" "$G/nmb-calls.txt" "$R/guest/nmb-remote.c"

INC=(-I"$AM/bridge" -I"$AM" -I"$R" -I"$R/guest" -I"$G" ${SAN:-})
clang -std=gnu11 -O2 -g -Wall -Wextra -Werror -DDDGPU_TCP "${INC[@]}" -c "$R/guest/nmb-remote.c" -o "$OUT/obj/nmb-remote.o"
clang++ -std=c++20 -O2 -g -Wall -Wextra -Werror "${INC[@]}" -c "$G/nmb-stubs.cc" -o "$OUT/obj/nmb-stubs.o"
# Upstream's file as it is: its own warnings are its business (-w).
clang++ -std=c++20 -fobjc-arc -O2 -g -w "${INC[@]}" -x objective-c++ -c "$AM/NativeBridgeMetalFrontend.mm" -o "$OUT/obj/frontend.o"
clang++ -std=c++20 -fobjc-arc -O2 -g -Wall -Wextra -Werror "${INC[@]}" -x objective-c++ -c "$R/metal/AVFRemoteMetal.mm" -o "$OUT/obj/entry.o"
B=$OUT/AVFRemoteMetal.bundle/Contents
mkdir -p "$B/MacOS"
clang++ -bundle -o "$B/MacOS/AVFRemoteMetal" "$OUT"/obj/{entry,frontend,nmb-stubs,nmb-remote}.o \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -lobjc ${SAN:-}
python3 - "$B/Info.plist" <<'EOF'
import plistlib, sys
open(sys.argv[1], 'wb').write(plistlib.dumps(dict(
    CFBundleIdentifier='dev.darwindroid.AVFRemoteMetal', CFBundleExecutable='AVFRemoteMetal', CFBundlePackageType='BNDL',
    CFBundleName='AVFRemoteMetal', CFBundleVersion='1', CFBundleShortVersionString='1', CFBundleSupportedPlatforms=['MacOSX']),
    fmt=plistlib.FMT_XML))
EOF
clang -std=gnu11 -fobjc-arc -O2 -g -Wall -Wextra -Werror "${INC[@]}" -o "$OUT/avf-metal-probe" "$R/metal/avf-metal-probe.m" \
  -framework Foundation -framework Metal -framework QuartzCore -framework IOSurface -framework AppKit -framework CoreGraphics
clang -std=gnu11 -fobjc-arc -O2 -g -Wall -Wextra -Werror ${SAN:-} -o "$OUT/avf-ca-census" "$R/metal/avf-ca-census.m" \
  -framework Foundation -framework Metal -framework QuartzCore -framework CoreGraphics
clang -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -I"$AM/bridge" -I"$R" -I"$HERE/stub" ${SAN:-} -o "$OUT/host-serve" \
  "$HERE/host-serve.c" "$R/app/ddgpu.c" "$HERE/mock-nmb.c" -lm
clang -std=gnu11 -O2 -g -Wall -Wextra -Werror ${SAN:-} -o "$OUT/ws-dry" "$HERE/ws-dry.c" -framework IOKit -framework CoreFoundation -lobjc
clang -std=gnu11 -fobjc-arc -O2 -g -Wall -Wextra -Werror ${SAN:-} -o "$OUT/ws-frames" "$HERE/ws-frames.m" -framework Foundation \
  -framework Metal -framework IOSurface -framework IOKit -framework QuartzCore

echo "run-metal-host-test: $(head -1 "$G/nmb-calls.txt" | sed 's/^# //'); port $PORT, output in $OUT"
printf '%s 10   # port, seconds\n' "$PORT" > "$OUT/flag"
status=0
for from in bundle system; do
  "$OUT/host-serve" "$PORT" > "$OUT/server-$from.txt" 2> "$OUT/server-log-$from.txt" &
  server=$!
  flag=(); [ $from = system ] && flag=(-S)
  AVF_REMOTE_METAL_FLAG="$OUT/flag" "$OUT/avf-metal-probe" ${flag[@]+"${flag[@]}"} -b "$OUT/AVFRemoteMetal.bundle" -p "$PORT" "$@" \
    2>&1 | tee "$OUT/probe-$from.txt" || status=$?
  wait "$server" || status=$?
  cat "$OUT/server-$from.txt"
  grep -q 'avf-metal-probe: PASS' "$OUT/probe-$from.txt" || status=1
done

# gp40: a view the app refuses (v: Weather's VFX had one refused and died 30 ms later) and a CAMetalLayer's drawables (l: an app's own
# drawing in the surfaces WindowServer composites), with the device apps get (-S). The app's line names both textures' shapes.
vl=0
"$OUT/host-serve" "$PORT" > "$OUT/server-vl.txt" 2> "$OUT/server-log-vl.txt" &
server=$!
AVF_REMOTE_METAL_FLAG="$OUT/flag" "$OUT/avf-metal-probe" -S -b "$OUT/AVFRemoteMetal.bundle" -p "$PORT" -t vl > "$OUT/probe-vl.txt" 2>&1 ||
  vl=$?
wait "$server" || vl=$?
grep 'refused view\|layer\|avf-metal-probe: \(PASS\|FAIL\)' "$OUT/probe-vl.txt" | cut -c1-300 | sed 's/^/vl: /'
for line in 'avf-metal-probe: refused view: a view object (retain count 1), its blit.s command buffer status 4, the buffer untouched; 2 objects failed' \
  'last: op 47 object [0-9]*: encoder call 12: no such object [0-9]*); a draw after it right; the view freed once released' \
  'avf-metal-probe: layer left framebufferOnly, as apps leave it: a ' \
  'avf-metal-probe: layer: 3 drawables of 320x200 drawn on the device, each surface right as the CPU reads it' 'avf-metal-probe: PASS'; do
  grep -q -- "$line" "$OUT/probe-vl.txt" || { echo "run-metal-host-test: vl: no line with: $line"; vl=1; }
done
grep -q 'op 17 id [0-9]*: texture view of [0-9]* (format 25: the whole texture) of a 2D 16x16x1 in format 70, 1 levels, 1 slices, 1 samples, usage 0x1: the mock views only formats of the same texel size' \
  "$OUT/server-log-vl.txt" || { echo "run-metal-host-test: vl: the app named no shapes for the refused view"; vl=1; }
if [ "$vl" = 0 ]; then echo "run-metal-host-test: vl ok"; else echo "run-metal-host-test: vl FAILED"; status=1; fi

# gp42: a CAMetalLayer's drawables in Apple's extended-range formats (e), with the device apps get (-S): the device answers
# supportsExtendedXR10Formats YES, setPixelFormat: takes BGR10_XR_sRGB and BGRA10_XR_sRGB (gp41: Weather died there), and the surfaces
# ('w30r', 'w40a') hold Metal's codes through the app's RGBA16Float stand-ins (ddgpu.c, "extended range over a buffer"), whose
# conversions the mock's cached memory checks as the GPU's. The layers left framebufferOnly get this Mac's lossless-compressed surfaces
# ('&w3r', '&w4a', tiled), which the bridge cannot draw: the app refuses those two textures, as it did before, and nothing else.
xr=0
"$OUT/host-serve" "$PORT" > "$OUT/server-e.txt" 2> "$OUT/server-log-e.txt" &
server=$!
AVF_REMOTE_METAL_FLAG="$OUT/flag" "$OUT/avf-metal-probe" -S -b "$OUT/AVFRemoteMetal.bundle" -p "$PORT" -t e > "$OUT/probe-e.txt" 2>&1 ||
  xr=$?
wait "$server" || xr=$?
grep 'layer\|avf-metal-probe: \(PASS\|FAIL\)' "$OUT/probe-e.txt" | cut -c1-300 | sed 's/^/e: /'
grep 'extended range' "$OUT/server-log-e.txt" | cut -c1-300 | sed 's/^/e app: /'
for line in 'avf-metal-probe: extended-range layers: the device answers supportsExtendedXR10Formats YES' \
  'avf-metal-probe: layer BGR10_XR_sRGB left framebufferOnly, as apps leave it: a ' \
  'avf-metal-probe: layer BGR10_XR_sRGB: 3 drawables of 320x200 drawn on the device, each surface Metal.s codes (clear inside 0-1, triangle outside; off by [01])' \
  'avf-metal-probe: layer BGR10_XR_sRGB: getBytes = surface, hash = surface, replaceRegion/getBytes exact, the replaced texels through a loading pass off by [01]' \
  'avf-metal-probe: layer BGRA10_XR_sRGB: 3 drawables of 320x200 drawn on the device, each surface Metal.s codes (clear inside 0-1, triangle outside; off by [01])' \
  'avf-metal-probe: layer BGRA10_XR_sRGB: getBytes = surface, replaceRegion/getBytes exact, the replaced texels through a loading pass off by [01]' \
  'avf-metal-probe: PASS'; do
  grep -q -- "$line" "$OUT/probe-e.txt" || { echo "run-metal-host-test: e: no line with: $line"; xr=1; }
done
for line in 'extended range: texture [0-9]* over buffer [0-9]* (offset 0, rows 1280) in format 555, 320x200, usage [0-9a-fx]*: an RGBA16Float stand-in, rows 2560, its memory cached, not coherent' \
  'extended range: texture [0-9]* over buffer [0-9]* (offset 0, rows 2560) in format 553, 320x200, usage [0-9a-fx]*: an RGBA16Float stand-in, rows 2560, its memory cached, not coherent' \
  'extended range this session: [1-9][0-9]* textures over buffers as RGBA16Float stand-ins, 2 refused; [1-9][0-9]* conversions in' \
  'op 18 id [0-9]*: texture over buffer [0-9]* in extended-range format 555 (320x200, offset 0, rows 20480): rows outside its buffer' \
  'op 18 id [0-9]*: texture over buffer [0-9]* in extended-range format 553 (320x200, offset 0, rows 40960): rows outside its buffer'; do
  grep -q -- "$line" "$OUT/server-log-e.txt" || { echo "run-metal-host-test: e: the app has no line with: $line"; xr=1; }
done
if [ "$xr" = 0 ]; then echo "run-metal-host-test: e ok"; else echo "run-metal-host-test: e FAILED"; status=1; fi

# gp45: pipelines with linked functions (f), as Weather's VFX scene makes them (MTLLinkedFunctions functions and privateFunctions of
# each stage, and of a compute descriptor), with the device apps get (-S): the frontend's lists reach the app and the mock libnmb,
# function by function, and the pipelines draw and fill.
linked=0
"$OUT/host-serve" "$PORT" > "$OUT/server-f.txt" 2> "$OUT/server-log-f.txt" &
server=$!
AVF_REMOTE_METAL_FLAG="$OUT/flag" "$OUT/avf-metal-probe" -S -b "$OUT/AVFRemoteMetal.bundle" -p "$PORT" -t f > "$OUT/probe-f.txt" 2>&1 ||
  linked=$?
wait "$server" || linked=$?
grep 'linked\|avf-metal-probe: \(PASS\|FAIL\)' "$OUT/probe-f.txt" | cut -c1-300 | sed 's/^/f: /'
grep 'linked' "$OUT/server-log-f.txt" | cut -c1-300 | sed 's/^/f app: /'
for line in 'avf-metal-probe: linked pipelines made: render, and compute (max threads 1024, execution width 32)' \
  'avf-metal-probe: render 1280x800 (clear + triangle): status completed' \
  'avf-metal-probe: compute 65536 words + blit copy: status completed, .* 0 wrong, 0 wrong in the copy' 'avf-metal-probe: PASS'; do
  grep -q -- "$line" "$OUT/probe-f.txt" || { echo "run-metal-host-test: f: no line with: $line"; linked=1; }
done
for line in 'mock-nmb: render pipeline linked functions: \[\] \[dd_probe_fill\] \[dd_probe_vertex dd_probe_fill\] \[dd_probe_fragment\]' \
  'mock-nmb: compute pipeline linked functions: \[dd_probe_vertex\] \[dd_probe_fragment dd_probe_vertex\]' \
  'render pipeline [0-9]*: made, .* (linked functions: vertex 0 + 1 private, fragment 2 + 1 private)' \
  'compute pipeline [0-9]*: made, .* (linked functions: 1 + 2 private)'; do
  grep -q -- "$line" "$OUT/server-log-f.txt" || { echo "run-metal-host-test: f: the app has no line with: $line"; linked=1; }
done
if [ "$linked" = 0 ]; then echo "run-metal-host-test: f ok"; else echo "run-metal-host-test: f FAILED"; status=1; fi

# gp50 (task 13): the window test's frames and drawables with a CARenderer of the probe's own in WindowServer's place (R), with the
# device apps get (-S): CoreAnimation's image queue between the layer and its compositor, no window. Its lines must be there and the
# frames keep their pace (the numbers are this Mac's; the tablet's are the point: avf/docs/reports/gpu-app-renderer.md, "Task 13").
rl=0
"$OUT/host-serve" "$PORT" > "$OUT/server-R.txt" 2> "$OUT/server-log-R.txt" &
server=$!
AVF_REMOTE_METAL_FLAG="$OUT/flag" "$OUT/avf-metal-probe" -S -b "$OUT/AVFRemoteMetal.bundle" -p "$PORT" -t R -d 2 > "$OUT/probe-R.txt" 2>&1 ||
  rl=$?
wait "$server" || rl=$?
grep 'renderer: \|avf-metal-probe: \(PASS\|FAIL\)' "$OUT/probe-R.txt" | cut -c1-300 | sed 's/^/R: /'
for line in 'avf-metal-probe: renderer: a CARenderer on the device composites the layer 30 times a second' \
  'avf-metal-probe: renderer: [0-9]* frames drawn, presented and right in their surfaces in ' \
  'avf-metal-probe: renderer: nextDrawable took under 2 ms [0-9]* times' \
  'avf-metal-probe: renderer: a drawable came back [0-9.]* ms after its present (worst [0-9.]*), [0-9.]* frames later; WindowServer let go' \
  'avf-metal-probe: renderer: of [0-9]* drawables given back, the handler had come before nextDrawable was asked' \
  'avf-metal-probe: renderer: [1-9][0-9]* frames composited meanwhile' 'avf-metal-probe: PASS'; do
  grep -q -- "$line" "$OUT/probe-R.txt" || { echo "run-metal-host-test: R: no line with: $line"; rl=1; }
done
drawn=$(sed -n 's/.*renderer: \([0-9]*\) frames drawn.*/\1/p' "$OUT/probe-R.txt")
[ "${drawn:-0}" -ge 30 ] || { echo "run-metal-host-test: R: ${drawn:-no} frames in 2 s (30 or more expected)"; rl=1; }
if [ "$rl" = 0 ]; then echo "run-metal-host-test: R ok"; else echo "run-metal-host-test: R FAILED"; status=1; fi

# gp47: video frames (y; nmb-remote.c and ddgpu.c, "video frames"), with the device apps get (-S): two-plane surfaces as a decoder's
# ('420v' BT.709, '420f' full range BT.601, 'x420' 10-bit BT.2020), textures over plane 0 and plane 1 holding the planes' bytes, and
# QuartzCore's YCbCr texture over plane 0 (500, 505), which the app makes with nmb_texture_new_on_surface (the mock converts on the
# CPU as the bridge's kernel does): right as made, after the next frame by a blit (the surface's pages sent once before it, not on a
# second blit with nothing new) and as a new texture over the recycled surface; gp49 (task 10): every picture read through a blit,
# then drawn again (a new texture over the unchanged surface: no page sent, the app's conversion of the bytes it has) and over the
# surface imported again (every held import let go: a new import, counted as a surface imported again); BGRA8Unorm over a plane and
# YCbCr over plane 1 refused with their reason. Then (gp49) the CPU's read refused as on the tablet, and two wrong conversions
# caught. Then the old path: ycbcr=0 in the app's ddgpu-trace.txt, the guest's switch (AVF_GPU_VIDEO=0, the app's
# answer not used for video; before task 12 it was not asked), and an app before gp47 (host-serve-gp46: ddgpu.c built with -DDDGPU_BEFORE_GP47, "unknown op 56"): the YCbCr texture
# refused with its reason, the planes still right.
clang -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -DDDGPU_BEFORE_GP47 -I"$AM/bridge" -I"$R" -I"$HERE/stub" ${SAN:-} \
  -o "$OUT/host-serve-gp46" "$HERE/host-serve.c" "$R/app/ddgpu.c" "$HERE/mock-nmb.c" -lm
video() {   # video NAME SERVER PROBE-ENV SERVER-ENV [REASON STATE]
  local name=$1 server=$2 penv=$3 senv=$4 reason=${5:-} state=${6:-} ok=0 line f dir=$OUT/video-$1
  rm -rf "$dir"
  mkdir -p "$dir/files"
  echo 'ycbcr=0   # the host test: video frames not converted in the app' > "$dir/files/ddgpu-trace.txt"
  env $senv "$OUT/$server" "$PORT" > "$dir/server.txt" 2> "$dir/server-log.txt" &
  server=$!
  env AVF_REMOTE_METAL_FLAG="$OUT/flag" $penv "$OUT/avf-metal-probe" -S -b "$OUT/AVFRemoteMetal.bundle" -p "$PORT" -t y \
    > "$dir/probe.txt" 2>&1 || ok=$?
  wait "$server" || ok=$?
  grep 'video\|avf-metal-probe: \(PASS\|FAIL\)' "$dir/probe.txt" | cut -c1-300 | sed "s/^/video $name: /" || true
  grep 'video\|op 5[67] ' "$dir/server-log.txt" | cut -c1-300 | sed "s/^/video $name (app): /" || true
  grep -q 'avf-metal-probe: PASS' "$dir/probe.txt" || ok=1
  local cpu='right, off 0 '
  [ "$name" = no-cpu ] && cpu='wrong, off [0-9]* (worst [0-9]*; not checked'
  if [ "$name" = on ] || [ "$name" = no-cpu ]; then
    for f in '420v (ITU_R_709_2, video range)' '420f (BT.601, full range)' 'x420 (ITU_R_2020, video range)'; do
      grep -q -- "avf-metal-probe: video $f: planes right; made right, off 0 (worst [0-9]*); next frame by a blit right, off 0 (worst [0-9]*), 1 binds sent the surface again; the blit again right, off 0, 0 more; a new texture over the next frame right, off 0 (worst [0-9]*); 2 YCbCr textures made, 0 refused in the app" \
        "$dir/probe.txt" || { echo "video $name: no right line for $f"; ok=1; }
      grep -q -- "avf-metal-probe: video ${f%% *}: drawn again (a new texture over the unchanged surface) right, off 0 (worst [0-9]*), 1 made with no page sent; imported again right, off 0 (worst [0-9]*), 1 first over their import, 1 over a surface imported again; the CPU's read as made $cpu" \
        "$dir/probe.txt" || { echo "video $name: no right line for $f drawn again and imported again"; ok=1; }
    done
    for line in 'video frames: 12 YCbCr textures converted in the app (0 refused there), 6 plane textures, 2 refused here; the app converts them; 3 binds sent a surface again (its seed moved); 9 made with no page sent (the app had the bytes), 6 first over their import, 3 over a surface imported again$' \
      "video refusals: BGRA8Unorm over plane 0 refused (nmb-remote: a texture in format 80 over plane 0 of a '420v' surface is not forwarded"; do
      grep -q -- "$line" "$dir/probe.txt" || { echo "video $name: no line with: $line"; ok=1; }
    done
    for line in "video frame: texture [0-9]* in format 500 over buffer [0-9]* ('420v' 64x36, luma at 0 rows 64, chroma at 4096 rows 64, matrix 1), converted by the bridge" \
      'video frames this session: 12 YCbCr textures over surfaces converted by the bridge, 0 refused; 3 over the bytes the last one over that buffer had, 6 the first over their buffer, 0 over a buffer that never got the guest.s bytes' \
      "video frame: texture [0-9]* in format 500 over buffer [0-9]* ('420v' 64x36, .*), converted by the bridge; over the bytes the last texture over it had" \
      "mock-nmb: YCbCr texture 0x[0-9a-f]* (format 505, 64x36, 'x420') converted again (the seed moved)"; do
      grep -q -- "$line" "$dir/server-log.txt" || { echo "video $name: the app has no line with: $line"; ok=1; }
    done
  else
    for f in 420v 420f x420; do
      grep -q -- "avf-metal-probe: video $f: planes right; the YCbCr texture refused (nmb-remote: $reason: format 50[05] over '$f')" \
        "$dir/probe.txt" || { echo "video $name: no refusal line for $f"; ok=1; }
    done
    grep -q -- "video frames: 0 YCbCr textures converted in the app (0 refused there), 6 plane textures, 5 refused here; the app $state" \
      "$dir/probe.txt" || { echo "video $name: no counts line"; ok=1; }
    ! grep -q 'video frame: texture' "$dir/server-log.txt" || { echo "video $name: the app made a YCbCr texture"; ok=1; }
  fi
  if [ "$ok" = 0 ]; then echo "run-metal-host-test: video $name ok"; else echo "run-metal-host-test: video $name FAILED"; status=1; fi
}
video on host-serve '' ''
# gp49 (task 10): the tablet's bridge refuses a YCbCr texture's bytes to the CPU (gp47t: probe -t y failed there only at its CPU
# reads); the mock's MOCK_NMB_YCBCR_NO_CPU=1 refuses them so: every picture is read through a blit, so it passes, the CPU's read
# said as wrong and not checked.
video no-cpu host-serve '' MOCK_NMB_YCBCR_NO_CPU=1
grep -q 'Refused(TextureBytesPrivate)' "$OUT/video-no-cpu/server-log.txt" ||
  { echo "run-metal-host-test: video no-cpu: the app did not refuse the CPU's read"; status=1; }
# And a wrong conversion is still caught (the mock's MOCK_NMB_YCBCR_WRONG): BT.601 for every matrix, every step of '420v' and 'x420'
# wrong; never converted again, the next frame by a blit wrong for each.
wrong() {   # wrong NAME LINE...: the probe must FAIL with each line
  local name=$1 ok=0 line dir=$OUT/video-wrong-$1
  shift
  mkdir -p "$dir"
  MOCK_NMB_YCBCR_WRONG=$name "$OUT/host-serve" "$PORT" > "$dir/server.txt" 2> "$dir/server-log.txt" &
  local server=$!
  AVF_REMOTE_METAL_FLAG="$OUT/flag" "$OUT/avf-metal-probe" -S -b "$OUT/AVFRemoteMetal.bundle" -p "$PORT" -t y > "$dir/probe.txt" 2>&1 &&
    { echo "video wrong-$name: the probe passed"; ok=1; }
  wait "$server" || true
  grep 'avf-metal-probe: FAIL ' "$dir/probe.txt" | cut -c1-200 | sed "s/^/video wrong-$name: /" || true
  for line in "$@"; do
    case "$line" in
      !*) ! grep -q -- "${line#!}" "$dir/probe.txt" || { echo "video wrong-$name: a line it must not have: ${line#!}"; ok=1; } ;;
      *) grep -q -- "$line" "$dir/probe.txt" || { echo "video wrong-$name: no line with: $line"; ok=1; } ;;
    esac
  done
  if [ "$ok" = 0 ]; then echo "run-metal-host-test: video wrong-$name ok"; else echo "run-metal-host-test: video wrong-$name FAILED"; status=1; fi
}
wrong matrix 'FAILED: video 420v: the picture as made is not right' 'FAILED: video x420: the picture over the surface imported again is not right' \
  'FAILED: video 420v: the picture drawn again over the unchanged surface is not right' '!FAILED: video 420f'
wrong stale 'FAILED: video 420v: the picture after the next frame, by a blit is not right' \
  'FAILED: video x420: the picture after the next frame, by a blit is not right' 'avf-metal-probe: FAIL (6: '
APP_NONE='the app converts no YCbCr surface (an app before gp47, or ycbcr=0 in its ddgpu-trace.txt)'
video app-off host-serve AVF_METAL_PROBE_NO_YCBCR=1 "HOST_SERVE_FILES=$OUT/video-app-off/files" "$APP_NONE" 'converts none'
video guest-off host-serve 'AVF_METAL_PROBE_NO_YCBCR=2 AVF_GPU_VIDEO=0' '' \
  'video frames are off here (AVF_GPU_VIDEO or /var/db/AVFRemoteMetal.video)' 'was not asked (off here'
! grep -q 'op 56 ' "$OUT/video-guest-off/server-log.txt" || { echo "run-metal-host-test: video guest-off: the app refused the question"; status=1; }
grep -q 'video frames: not converted (ycbcr=0)' "$OUT/video-app-off/server-log.txt" ||
  { echo "run-metal-host-test: video app-off: no line that the app has it off"; status=1; }
video gp46-app host-serve-gp46 AVF_METAL_PROBE_NO_YCBCR=1 '' "$APP_NONE" 'converts none'
grep -q 'op 56 id 0: unknown op 56' "$OUT/video-gp46-app/server-log.txt" ||
  { echo "run-metal-host-test: video gp46-app: the app before gp47 did not refuse the question"; status=1; }

# Task 12: fences (F; nmb-remote.c and ddgpu.c, "fences"), with the device apps get (-S): newFence answers a fence the app makes, and a
# command buffer whose encoders are ordered by three of them (one updated after a render pass's fragment stage) completes with every
# word and texel right, where the frontend refused it before ("foreign fence"). The mock counts each fence's updates and waits. Then
# the old path: fences=0 in the app's ddgpu-trace.txt, and an app before gp47 (host-serve-gp46, which refuses UG_FEATURES): newFence
# is nil (AVF_METAL_PROBE_FENCES=none) and the guest says why.
fences() {   # fences NAME SERVER PROBE-ENV SERVER-ENV
  local name=$1 server=$2 penv=$3 senv=$4 ok=0 line dir=$OUT/fences-$1
  rm -rf "$dir"
  mkdir -p "$dir/files"
  echo 'fences=0   # the host test: no fences in the app' > "$dir/files/ddgpu-trace.txt"
  env $senv "$OUT/$server" "$PORT" > "$dir/server.txt" 2> "$dir/server-log.txt" &
  server=$!
  env AVF_REMOTE_METAL_FLAG="$OUT/flag" $penv "$OUT/avf-metal-probe" -S -b "$OUT/AVFRemoteMetal.bundle" -p "$PORT" -t F \
    > "$dir/probe.txt" 2>&1 || ok=$?
  wait "$server" || ok=$?
  grep 'fence\|avf-metal-probe: \(PASS\|FAIL\)' "$dir/probe.txt" | cut -c1-300 | sed "s/^/fences $name: /" || true
  grep 'fence' "$dir/server-log.txt" | cut -c1-300 | sed "s/^/fences $name (app): /" || true
  grep -q 'avf-metal-probe: PASS' "$dir/probe.txt" || ok=1
  if [ "$name" = on ]; then
    grep -q -- 'avf-metal-probe: fences: 3 made; fill, compute, copy, a render pass.s clear and a copy of it ordered by them: status completed, .* 0 wrong words, 0 wrong in the copy, 0 wrong texels$' \
      "$dir/probe.txt" || { echo "fences $name: no right line"; ok=1; }
    grep -q 'fences this session: 3 made, 0 refused; 3 updates and 3 waits encoded' "$dir/server-log.txt" ||
      { echo "fences $name: the app has no line that it made 3 and encoded 3 updates and 3 waits"; ok=1; }
    [ "$(grep -c 'fences: the first of this session made (fence [0-9]*)' "$dir/server-log.txt")" = 1 ] ||
      { echo "fences $name: the app did not say its first fence once"; ok=1; }
    [ "$(grep -c 'mock-nmb: fence released after 1 updates and 1 waits (stages 0)' "$dir/server-log.txt")" = 2 ] &&
      grep -q 'mock-nmb: fence released after 1 updates and 1 waits (stages 0x2)' "$dir/server-log.txt" ||
      { echo "fences $name: the mock did not count 1 update and 1 wait of each fence (one after the fragment stage)"; ok=1; }
    ! grep -q 'foreign fence\|nmb-remote: the app makes no fences' "$dir/probe.txt" || { echo "fences $name: refused here"; ok=1; }
  else
    for line in 'avf-metal-probe: fences: newFence nil, as expected (the app makes none)' \
      'nmb-remote: the app makes no fences (an app before task 12, or fences=0 in its ddgpu-trace.txt): newFence is nil'; do
      grep -q -- "$line" "$dir/probe.txt" || { echo "fences $name: no line with: $line"; ok=1; }
    done
    ! grep -q 'op 58 \|fences this session\|fences: the first' "$dir/server-log.txt" || { echo "fences $name: the app was asked for a fence"; ok=1; }
  fi
  if [ "$ok" = 0 ]; then echo "run-metal-host-test: fences $name ok"; else echo "run-metal-host-test: fences $name FAILED"; status=1; fi
}
fences on host-serve '' ''
fences app-off host-serve AVF_METAL_PROBE_FENCES=none "HOST_SERVE_FILES=$OUT/fences-app-off/files"
grep -q 'trace: ddgpu-trace.txt: no trace; .*; fences: off (fences=0)' "$OUT/fences-app-off/server-log.txt" ||
  { echo "run-metal-host-test: fences app-off: no line that the app has them off"; status=1; }
fences gp46-app host-serve-gp46 AVF_METAL_PROBE_FENCES=none ''

# WS1a, the census (metal/avf-ca-census.m): QuartzCore's Metal renderer through CARenderer, first on this Mac's GPU (the reference: every
# check must pass; REFERENCE=0 skips it on a Mac without one), then on the remote device (-S) against the mock app. The mock runs no CA
# shader, so the census there must only complete: CA stops at the first function it cannot have, and the census names it.
if [ "${REFERENCE:-1}" != 0 ]; then
  "$OUT/avf-ca-census" -m -j "$OUT/census-reference" -o "$OUT/census-reference.ppm" > "$OUT/census-reference.txt" 2>&1 || status=$?
  grep -E 'avf-ca-census: (PASS|FAIL|DONE)' "$OUT/census-reference.txt"
  grep -q 'avf-ca-census: DONE: CA rendered the frame and every check passed' "$OUT/census-reference.txt" || status=1
fi
"$OUT/host-serve" "$PORT" > "$OUT/server-census.txt" 2> "$OUT/server-log-census.txt" &
server=$!
AVF_REMOTE_METAL_FLAG="$OUT/flag" "$OUT/avf-ca-census" -S -b "$OUT/AVFRemoteMetal.bundle" -p "$PORT" -j "$OUT/census" \
  > "$OUT/census.txt" 2>&1 || true
wait "$server" || true
sed -n '/---- census ----/,$p' "$OUT/census.txt"
grep -q 'avf-ca-census: DONE: ' "$OUT/census.txt" && grep -q 'avf-ca-census: journal ' "$OUT/census.txt" || status=1

# WindowServer milestone 1, step 1: the dry run. Each case: the line it must print, and the result (0 none, 2 passed, 3 failed or no app).
printf '%s 2   # port, seconds\n' "$PORT" > "$OUT/ws-flag"
TRYING=$OUT/ws.trying
ws() {   # ws NAME MODE RESULT LINE [with-app]
  local name=$1 mode=$2 want=$3 line=$4 server=
  [ "${5:-}" = with-app ] && { "$OUT/host-serve" "$PORT" > "$OUT/server-ws-$name.txt" 2> "$OUT/server-log-ws-$name.txt" & server=$!; }
  AVF_GPU_WS=$mode AVF_REMOTE_METAL_FLAG="$OUT/ws-flag" AVF_REMOTE_METAL_TRYING=$TRYING \
    "$OUT/ws-dry" "$OUT/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" 20 > "$OUT/ws-$name.txt" 2>&1 || true
  [ -n "$server" ] && { wait "$server" || true; }
  grep 'AVFRemoteMetal: WindowServer\|ws-dry:' "$OUT/ws-$name.txt" | sed "s/^/ws $name: /"
  if grep -q "ws-dry: result $want" "$OUT/ws-$name.txt" && grep -q "$line" "$OUT/ws-$name.txt" && [ ! -e "$TRYING" ]; then
    echo "run-metal-host-test: ws $name ok"
  else
    echo "run-metal-host-test: ws $name FAILED"; status=1
  fi
}
rm -f "$TRYING"
ws off 0 0 'not the boot argument avf-gpu-ws'
ws noapp dry 3 'no app within 2 s'
ws app dry 2 'dry run: PASS' with-app
touch "$TRYING"
ws guard dry 3 'left from a try that went down with WindowServer'

# Step 2. Each case: the flag, the exit status it must end with (86: the watchdog, AVF_REMOTE_METAL_WATCHDOG_EXIT), whether the guard
# must be left, the app or none, disconnect or -, then the lines it must print. METAL2VULKAN_WAIT_SCHED_SURFACE=0: the frontend waits
# at waitUntilScheduled for a command buffer that wrote an IOSurface in any process but WindowServer; without its own wait, the gate's
# "all in the surface when scheduled" is the bridge's (present_after_write_back), as in WindowServer.
ws1() {   # ws1 NAME FLAG EXIT GUARD APP HOW LINE...
  local name=$1 flag=$2 want=$3 guard=$4 app=$5 how=$6 server= code=0 ok=1
  shift 6
  printf '%s   # port, seconds, trial, options\n' "$flag" > "$OUT/ws1-flag"
  [ "$app" = with-app ] && { "$OUT/host-serve" "$PORT" > "$OUT/server-ws1-$name.txt" 2> "$OUT/server-log-ws1-$name.txt" & server=$!; }
  local extra=(); [ "$how" = disconnect ] && extra=(disconnect)
  AVF_GPU_WS=1 AVF_REMOTE_METAL_FLAG="$OUT/ws1-flag" AVF_REMOTE_METAL_TRYING=$TRYING AVF_REMOTE_METAL_WATCHDOG_EXIT=86 \
    METAL2VULKAN_WAIT_SCHED_SURFACE=0 \
    "$OUT/ws-dry" "$OUT/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" 12 ${extra[@]+"${extra[@]}"} > "$OUT/ws1-$name.txt" 2>&1 ||
    code=$?
  [ -n "$server" ] && { wait "$server" || true; }
  grep 'AVFRemoteMetal: WindowServer\|ws-dry:' "$OUT/ws1-$name.txt" | cut -c1-250 | sed "s/^/ws1 $name: /"
  [ "$code" = "$want" ] || { echo "ws1 $name: exit status $code, not $want"; ok=0; }
  for line in "$@"; do grep -q -- "$line" "$OUT/ws1-$name.txt" || { echo "ws1 $name: no line with: $line"; ok=0; }; done
  if [ "$guard" = yes ]; then
    if [ -e "$TRYING" ]; then echo "ws1 $name: guard: $(cat "$TRYING")"; else echo "ws1 $name: no guard left"; ok=0; fi
  elif [ -e "$TRYING" ]; then echo "ws1 $name: the guard was left"; ok=0; fi
  if [ $ok = 1 ]; then echo "run-metal-host-test: ws1 $name ok"; else echo "run-metal-host-test: ws1 $name FAILED"; status=1; fi
}
rm -f "$TRYING"
ws1 noapp "$PORT 2" 0 no none - 'gate FAILED after' 'no app within 2 s' 'ws-dry: nil' 'ws-dry: result 3'
ws1 app "$PORT 2 0" 86 yes with-app disconnect 'gate PASSED in' 'IOSurfaces up and back (.*): every pixel right (all in the surface when scheduled)' \
  'acceleratorPort 0x[1-9a-f]' 'framebuffer compression off' 'ws-dry: device .*, acceleratorPort not 0' \
  'watchdog: the connection to the app ended' 'WindowServer exits here (code 86, no crash report); launchd starts it again'
grep -q 'the connection to the app ended' "$TRYING" 2>/dev/null || { echo "run-metal-host-test: ws1 app: the guard does not give the reason"; status=1; }
ws1 guard "$PORT 2" 0 no none - 'left from a try that went down with WindowServer' 'the guard says: the connection to the app ended' \
  'ws-dry: result 3'
ws1 trial "$PORT 2 6 wbonly=Framebuffer wb=written wbcheck=5 bogus display=X" 86 yes with-app - 'gate PASSED in' "5 s on the tablet's GPU" 'from 0 to 5 s: ' \
  'surfaces: [0-9]* imported' "'AVFRemoteMetal gate' 64x64 BGRA: 2 imports" 'command buffers, each: queued [0-9.]* ms, commit' \
  'presentations that waited for their write-back [0-9]' 'write-backs skipped 0 ' 'the trial of 6 s is over' \
  "write-backs only into surfaces named with 'Framebuffer'" "option 'bogus' is not one of this build's" \
  'WindowServer exits here (code 86, no crash report)' \
  'write-back: asked the app to compare written, all held every 5 command buffers' 'write-back, each: [0-9.]* ms, of it sending' \
  "option 'display=X' is for avf-gpu-ws=2; ignored"
# WS1 part 9: the app took the options (wb=, wbcheck=), and its whole compares found nothing outside the tracked ranges
grep -q 'write-back: compares the buffers written, all held every 5 command buffers' "$OUT/server-log-ws1-trial.txt" &&
  grep -q 'write-backs this session: .* missed 0 bytes' "$OUT/server-log-ws1-trial.txt" ||
  { echo "run-metal-host-test: ws1 trial: the app's log has no write-back mode or session line"; status=1; }
rm -f "$TRYING"

# WS2 part 1 (avf-gpu-ws=2, "the display"): ws-frames draws as SkyLight does (test/ws-frames.m): framebuffer A presented, B and a capture
# surface presented, the capture surface alone presented. The framebuffers must not be written back and the capture surface must be;
# the app must show A, then B, and nothing for the third; its overlay ends with B ((0.8, 0.6, 0.4, 1): RGBA cc 99 66 ff) at the
# framebuffer's 100x60 in RGBX (format 2). The trial (6 s) ends each case, with the display line in the last status.
#   frames  host-serve takes the surface away and gives it back once B is shown (HOST_SERVE_RESURFACE=2): the new surface shows B at once
#   late    no surface until the display's first presentation (the app's screen off; HOST_SERVE_SURFACE_LATE=1): the presentations
#           without one are answered so, and the surface given then shows the last frame at once
#   oldapp  an app before WS2 (host-serve-old, ddgpu.c built with -DDDGPU_BEFORE_WS2) refuses the display: the guest says so, stops
#           presenting, and the framebuffers are written back as with avf-gpu-ws=1
#   copyform (WS2 part 2, "the GPU's copy") the framebuffers' textures hold their texels apart from the buffer and never copy them back
#           (the mock's MOCK_NMB_COPY_FORM, as gp35's drag suggested of one framebuffer): the app shows the GPU's copy made at each
#           command buffer's end, so the overlay still ends with B, and it flags and logs that the bytes were behind it and why;
#           with the flag's option quiet (WS2 as the normal path) there is no line of frames every 5 s
clang -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -DDDGPU_BEFORE_WS2 -I"$AM/bridge" -I"$R" -I"$HERE/stub" ${SAN:-} \
  -o "$OUT/host-serve-old" "$HERE/host-serve.c" "$R/app/ddgpu.c" "$HERE/mock-nmb.c" -lm
clang -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -DDDGPU_BEFORE_GP48 -I"$AM/bridge" -I"$R" -I"$HERE/stub" ${SAN:-} \
  -o "$OUT/host-serve-gp47" "$HERE/host-serve.c" "$R/app/ddgpu.c" "$HERE/mock-nmb.c" -lm
printf '%s 2 6   # port, seconds, trial\n' "$PORT" > "$OUT/ws2-flag"
printf '%s 2 6 quiet\n' "$PORT" > "$OUT/ws2-flag-quiet"
# ws2 NAME SERVER ENV... -- LINE...: a line app: is looked for in the app's log, host: in host-serve's output, !: must not be in the
# guest's, !app: not in the app's log; WS2_FLAG names another flag file
ws2() {
  local name=$1 serve=$2 code=0 ok=1 server line
  shift 2
  local env=()
  while [ "$1" != -- ]; do env+=("$1"); shift; done
  shift
  env ${env[@]+"${env[@]}"} "$OUT/$serve" "$PORT" > "$OUT/server-ws2-$name.txt" 2> "$OUT/server-log-ws2-$name.txt" &
  server=$!
  env ${env[@]+"${env[@]}"} AVF_GPU_WS=2 AVF_REMOTE_METAL_FLAG="${WS2_FLAG:-$OUT/ws2-flag}" AVF_REMOTE_METAL_TRYING=$TRYING \
    AVF_REMOTE_METAL_WATCHDOG_EXIT=86 METAL2VULKAN_WAIT_SCHED_SURFACE=0 \
    "$OUT/ws-frames" "$OUT/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" 12 > "$OUT/ws2-$name.txt" 2>&1 || code=$?
  wait "$server" || true
  grep 'AVFRemoteMetal: WindowServer: \(gate\|the display\|display:\|.*CA Framebuffer\|.*CaptureSurface\|watchdog\|[0-9]* s: \)\|ws-frames:\|nmb-remote' \
    "$OUT/ws2-$name.txt" | cut -c1-250 | sed "s/^/ws2 $name: /"
  sed "s/^/ws2 $name: /" "$OUT/server-ws2-$name.txt"
  grep 'display\|failed\|refus' "$OUT/server-log-ws2-$name.txt" | cut -c1-250 | sed "s/^/ws2 $name (app): /"
  [ "$code" = 86 ] || { echo "ws2 $name: exit status $code, not 86"; ok=0; }
  for line in "$@"; do
    case "$line" in
      app:*) grep -q -- "${line#app:}" "$OUT/server-log-ws2-$name.txt" || { echo "ws2 $name: the app's log has no line with: ${line#app:}"; ok=0; } ;;
      host:*) grep -q -- "${line#host:}" "$OUT/server-ws2-$name.txt" || { echo "ws2 $name: host-serve has no line with: ${line#host:}"; ok=0; } ;;
      '!app:'*) ! grep -q -- "${line#!app:}" "$OUT/server-log-ws2-$name.txt" || { echo "ws2 $name: the app's log has a line it must not have: ${line#!app:}"; ok=0; } ;;
      !*) ! grep -q -- "${line#!}" "$OUT/ws2-$name.txt" || { echo "ws2 $name: a line it must not have: ${line#!}"; ok=0; } ;;
      *) grep -q -- "$line" "$OUT/ws2-$name.txt" || { echo "ws2 $name: no line with: $line"; ok=0; } ;;
    esac
  done
  if [ $ok = 1 ]; then echo "run-metal-host-test: ws2 $name ok"; else echo "run-metal-host-test: ws2 $name FAILED"; status=1; fi
  rm -f "$TRYING"
}
WS2_COMMON=('avf-gpu-ws=2: the gate waits for the app' 'gate PASSED in' 'ws-frames: PASS' 'the trial of 6 s is over'
  "QuartzCore's detached layers: off; CA_DISABLE_DETACHED (debug option [0-9]*) set\$"
  "ws-frames: QuartzCore's CA_DISABLE_DETACHED (debug option [0-9]*): 1 once the device was taken"
  "the display (avf-gpu-ws=2): the app shows the framebuffers named with 'CA Framebuffer' itself"
  "'SL.1:CaptureSurface' 32x32 BGRA: 1 imports (1 alive, [0-9.]* MiB), 2 write-backs" 'host:display size after the sessions 0$'
  'host:centre pixel RGBA cc 99 66 ff')
ws2 frames host-serve HOST_SERVE_RESURFACE=2 -- "${WS2_COMMON[@]}" \
  "'CA Framebuffer' 100x60 BGRA: 2 imports (2 alive, [0-9.]* MiB), 0 write-backs 0.0 MiB (+0.0), last never; shown by the app" \
  'display: 2 framebuffers shown by the app; 3 presentations sent, the app answered 2 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new' \
  '[0-9] presentations in [0-9]* s .*; the app showed 2' \
  'host:resurface: the display 100x60, the new surface showed the last frame at once (centre pixel RGBA cc9966ff' \
  'host:3 frames posted, 100x60 format 2, centre pixel' \
  "app:display: buffer [0-9]* is one of the guest's display framebuffers (100x60 BGRA): kept here" \
  "app:display: the guest's presentations are shown here: framebuffer [0-9]*, 100x60 BGRA (row [0-9]* bytes) on the overlay surface: shown" \
  'app:display this session: 2 framebuffers, 3 presentations: 2 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new' \
  'post [0-9.]* ms each; 0 with the framebuffer.s bytes behind the app.s GPU copy' \
  "app:display: command buffer [0-9]* renders into framebuffer [0-9]* through texture [0-9]* (attachment 0, 100x60 format 80 type 2" \
  "app:on the overlay surface: shown, copy [0-9.]* ms, from the GPU's copy at its command buffer's end" \
  "app:display this session: .*2 shown from the GPU's copy, 0 from the framebuffer's bytes; 0 with the framebuffer's bytes behind"
# gp46: the app's line of a burst of the display's presentations (ws-frames' WS_FRAMES_BURST: frames 1-3 and 40 more without a pause,
# then 1.2 s and one more), with their rate and what the guest's commits uploaded meanwhile; nothing handed over (no producer).
ws2 burst host-serve WS_FRAMES_BURST=40 -- "${WS2_COMMON[@]}" 'ws-frames: a burst of 40 frames, a pause of 1.2 s, then B: completed' \
  'app:display: presentations 1-43 in [0-9.]* s ([0-9.]* a second); pages uploaded [0-9.]* MiB, handed over in the app 0.00 MiB (0 hand-offs, 0 refused)'
# gp49 (task 10, QuickTime's paused frame black; AVFRemoteMetal.mm, "detached layers"): WindowServer's QuartzCore is told not to take
# a layer (a paused video's surface) out of the frame for the display to show apart, which nothing here shows: CA_DISABLE_DETACHED,
# looked up by name and set once the gate has passed (every ws2 case: WS2_COMMON). The switch read again every second (as
# /var/db/AVFRemoteMetal.detach; AVF_REMOTE_METAL_DETACH_FILE here): ws-frames writes on into it after its frames, and the option is
# clear 1.5 s later; and AVF_GPU_DETACH=1, QuartzCore detaching as before gp49 from the start.
rm -f "$OUT/detach-switch"
ws2 detach-switch host-serve AVF_REMOTE_METAL_DETACH_FILE="$OUT/detach-switch" WS_FRAMES_DETACH_SWITCH="$OUT/detach-switch" -- \
  "${WS2_COMMON[@]}" "QuartzCore's detached layers now: on, as before gp49 ($OUT/detach-switch says so); CA_DISABLE_DETACHED (debug option [0-9]*) clear\$" \
  "ws-frames: $OUT/detach-switch says on: CA_DISABLE_DETACHED 0 1.5 s later"
ws2 detach-env host-serve AVF_GPU_DETACH=1 -- 'gate PASSED in' 'ws-frames: PASS' \
  "QuartzCore's detached layers: on, as before gp49 (AVF_GPU_DETACH says so); CA_DISABLE_DETACHED (debug option [0-9]*) clear\$" \
  "ws-frames: QuartzCore's CA_DISABLE_DETACHED (debug option [0-9]*): 0 once the device was taken" "!QuartzCore's detached layers now"
# gp48, frames in flight (nmb-remote.c and ddgpu.c, "frames in flight"): after frames 1-3, ws-frames' WS_FRAMES_FLIGHT=20 frames into
# A and B by turns as SkyLight ends them (commit, waitUntilScheduled, no waitUntilCompleted), 30 ms of encoding each, and every command
# buffer takes 30 ms more to run in the mock (MOCK_NMB_RUN_MS, one at a time as one GPU queue). On: the presentations of command
# buffers that write the framebuffers alone go before their command buffer is done (frame 1 and the 20; frames 2 and 3 write the
# capture surface too and wait as before), and the app waits for each before it shows it, so each shows its own frame (the centre
# pixels alternate, none is late) and a frame takes about 30 ms, not 60. Then the old path, waiting as before gp48: the guest's switch
# (AVF_GPU_FLIGHT=0), flight=0 in the app's ddgpu-trace.txt, an app before gp48 (host-serve-gp47: ddgpu.c built with
# -DDDGPU_BEFORE_GP48, whose UG_FEATURES offers none); each shows the same frames (and so does AVF_GPU_FLIGHT=2, two left not done
# at most). And late: flightms=1 in ddgpu-trace.txt, so
# that the app's wait runs out each time: it shows nothing then, the guest turns frames in flight off after 4 such answers and the
# rest wait as before; the overlay still ends with B.
FLIGHT_PIXELS="336699ff cc9966ff$(for i in $(seq 10); do printf ' 336699ff cc9966ff'; done)\$"
FLIGHT_ENV=(WS_FRAMES_FLIGHT=20 MOCK_NMB_RUN_MS=30)
mkdir -p "$OUT/files-flight"
printf 'flight=1 flightms=1000\n' > "$OUT/files-flight/ddgpu-trace.txt"
ws2 flight host-serve "${FLIGHT_ENV[@]}" HOST_SERVE_FILES="$OUT/files-flight" -- "${WS2_COMMON[@]}" \
  'ws-frames: 20 frames ended as SkyLight ends them (commit, waitUntilScheduled), 30 ms of encoding each: [0-9.]* ms a frame; the last one completed' \
  'display: 2 framebuffers shown by the app; 23 presentations sent, the app answered 22 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new' \
  'display: frames in flight: on (at most 1 left not done); 21 presentations sent before their command buffer was done, [0-9]* waited for an earlier one (.*); 2 waited for their own as before (2 may write another surface, 0 wrote no display framebuffer); 0 answered late by the app' \
  '[0-9]* presentations in [0-9]* s .*, [0-9]* in flight ([0-9]* waited for the one before, [0-9.]* ms each)' \
  "host:centre pixels posted, RGBA: $FLIGHT_PIXELS" \
  'app:trace: ddgpu-trace.txt: no trace; .*; frames in flight: offered (a presentation waits for its command buffer at most 1000 ms)' \
  'app:display this session: 2 framebuffers, 23 presentations: 22 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new' \
  'app:display this session: .*; in flight 21 (sent before their command buffer was done): 2[01] waited for it here, [0-9.]* ms each (worst [0-9.]* ms), 0 late' \
  'display: no AVFDisplayLink lease (debug.avf_display_lease: No such file or directory): its copies stay at their period' \
  'a presentation: [0-9]* records written in [0-9.]* ms ([0-9.]* writes, [0-9.]* by the timer), commits compared [0-9.]* MiB in [0-9.]* ms' \
  'display: no DroidVMDisplay lease (debug.droidvm_display_lease: No such file or directory, a kernel before 0007): it copies every swap'
# Task 16 (nmb-remote.c, "the send buffer"): a frame's records go in a few writes, not one each. The burst (ws-frames'
# WS_FRAMES_BURST: 40 frames without a pause) under the 5 s activity line, which says per presentation the records, the writes and
# those the flusher's timer made: on, the writes are at most half the records (7 a frame here; the commit's batch and the
# presentation) and the app reads every record with its stamp (the frames show; a stamp out of step ends the session, "lost this
# side's stream"); off (AVF_GPU_COALESCE=0, and the switch file as /var/db/AVFRemoteMetal.coalesce saying off) a write per record,
# as before. COALESCE_COMMON adds the 5 s line to the burst's.
coalesce_numbers() {   # NAME: "RECORDS WRITES TIMER" of the case's last activity line
  sed -n 's/.*a presentation: \([0-9]*\) records written in [0-9.]* ms (\([0-9.]*\) writes, \([0-9.]*\) by the timer).*/\1 \2 \3/p' \
    "$OUT/ws2-$1.txt" | tail -1
}
coalesce_writes() {   # NAME on|off
  local numbers records writes
  numbers=$(coalesce_numbers "$1")
  read -r records writes _ <<< "${numbers:-0 0 0}"
  echo "ws2 $1: a presentation: $records records in $writes writes"
  if [ "$2" = on ]; then
    awk -v r="$records" -v w="$writes" 'BEGIN { exit !(r >= 6 && w > 0 && w * 2 <= r) }' ||
      { echo "run-metal-host-test: ws2 $1: $writes writes for $records records, not a few: FAILED"; status=1; }
  else
    awk -v r="$records" -v w="$writes" 'BEGIN { exit !(r >= 6 && w >= r) }' ||
      { echo "run-metal-host-test: ws2 $1: $writes writes for $records records, not one each: FAILED"; status=1; }
  fi
}
COALESCE_COMMON=('ws-frames: a burst of 40 frames, a pause of 1.2 s, then B: completed' '!lost this side' '!app:the guest.s stream broke'
  '[0-9]* presentations in [0-9]* s .*; a presentation: [0-9]* records written in [0-9.]* ms ([0-9.]* writes, [0-9.]* by the timer)')
ws2 coalesce host-serve WS_FRAMES_BURST=40 -- "${WS2_COMMON[@]}" "${COALESCE_COMMON[@]}" \
  'app:display: presentations 1-43 in [0-9.]* s'
coalesce_writes coalesce on
ws2 coalesce-off host-serve WS_FRAMES_BURST=40 AVF_GPU_COALESCE=0 -- "${WS2_COMMON[@]}" "${COALESCE_COMMON[@]}" \
  'app:display: presentations 1-43 in [0-9.]* s'
coalesce_writes coalesce-off off
printf 'off\n' > "$OUT/coalesce-switch"
ws2 coalesce-file host-serve WS_FRAMES_BURST=40 AVF_REMOTE_METAL_COALESCE_FILE="$OUT/coalesce-switch" -- "${WS2_COMMON[@]}" \
  "${COALESCE_COMMON[@]}" "records: a write each, as before task 16 ($OUT/coalesce-switch says off)"
coalesce_writes coalesce-file off
# The guest's switch read again while WindowServer runs (as /var/db/AVFRemoteMetal.flight; AVF_REMOTE_METAL_FLIGHT_FILE here):
# ws-frames writes 0 into it after 10 of the 20 frames and pauses 1.5 s; the watchdog passes it on, and the other 10 wait as before.
rm -f "$OUT/flight-switch"
ws2 flight-switch host-serve "${FLIGHT_ENV[@]}" AVF_REMOTE_METAL_FLIGHT_FILE="$OUT/flight-switch" WS_FRAMES_FLIGHT_SWITCH="$OUT/flight-switch" -- \
  "${WS2_COMMON[@]}" "ws-frames: $OUT/flight-switch says 0 after 10 frames" \
  "display: frames in flight now off ($OUT/flight-switch)" \
  'display: 2 framebuffers shown by the app; 23 presentations sent, the app answered 22 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new' \
  "display: frames in flight: off ($OUT/flight-switch); 11 presentations sent before their command buffer was done, .*; 2 waited for their own as before" \
  "host:centre pixels posted, RGBA: $FLIGHT_PIXELS" \
  'app:display this session: .*; in flight 11 (sent before their command buffer was done): 1[01] waited for it here, .*, 0 late'
ws2 flight-2 host-serve "${FLIGHT_ENV[@]}" AVF_GPU_FLIGHT=2 -- "${WS2_COMMON[@]}" \
  'display: 2 framebuffers shown by the app; 23 presentations sent, the app answered 22 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new' \
  'display: frames in flight: on (at most 2 left not done); 21 presentations sent before their command buffer was done, [0-9]* waited for an earlier one (.*); .*; 0 answered late by the app' \
  "host:centre pixels posted, RGBA: $FLIGHT_PIXELS"
FLIGHT_OLD=('display: 2 framebuffers shown by the app; 23 presentations sent, the app answered 22 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new'
  'ws-frames: 20 frames ended as SkyLight ends them (commit, waitUntilScheduled), 30 ms of encoding each: [0-9.]* ms a frame; the last one completed'
  "host:centre pixels posted, RGBA: $FLIGHT_PIXELS" '!in flight (.* waited for the one before')
ws2 flight-off host-serve "${FLIGHT_ENV[@]}" AVF_GPU_FLIGHT=0 HOST_SERVE_FILES="$OUT/files-flight" -- "${WS2_COMMON[@]}" \
  "${FLIGHT_OLD[@]}" 'display: frames in flight: off (AVF_GPU_FLIGHT)' '!nmb-remote: the app offers no frames in flight' \
  'app:frames in flight: offered' '!app:display this session: .*in flight'
mkdir -p "$OUT/files-flight-app-off"
printf 'flight=0\n' > "$OUT/files-flight-app-off/ddgpu-trace.txt"
ws2 flight-app-off host-serve "${FLIGHT_ENV[@]}" HOST_SERVE_FILES="$OUT/files-flight-app-off" -- "${WS2_COMMON[@]}" "${FLIGHT_OLD[@]}" \
  'display: frames in flight: the app offers none (flight=0 there, or an app before gp48)' \
  'nmb-remote: the app offers no frames in flight (an app before gp48, or flight=0 in its ddgpu-trace.txt)' \
  'app:frames in flight: off (flight=0)'
ws2 flight-gp47-app host-serve-gp47 "${FLIGHT_ENV[@]}" -- "${WS2_COMMON[@]}" "${FLIGHT_OLD[@]}" \
  'display: frames in flight: the app offers none (flight=0 there, or an app before gp48)' '!app:display this session: .*in flight'
mkdir -p "$OUT/files-flight-late"
printf 'flightms=1\n' > "$OUT/files-flight-late/ddgpu-trace.txt"
ws2 flight-late host-serve "${FLIGHT_ENV[@]}" HOST_SERVE_FILES="$OUT/files-flight-late" -- "${WS2_COMMON[@]}" \
  'ws-frames: 20 frames ended as SkyLight ends them (commit, waitUntilScheduled), 30 ms of encoding each: [0-9.]* ms a frame; the last one completed' \
  'nmb-remote: frames in flight: the app answered 4 presentations late (their command buffer not done in its wait): off now' \
  'display: frames in flight: off after late answers; 4 presentations sent before their command buffer was done, .*; 4 answered late by the app' \
  'app:frames in flight: offered (a presentation waits for its command buffer at most 1 ms)' \
  'app:display: presentation [0-9]* waited [0-9]* ms for command buffer [0-9]*, which is not done: not shown (flightms=1)' \
  'app:display this session: .*; in flight 4 (sent before their command buffer was done): 4 waited for it here, .*, 4 late'
# The time a frame took: with frames in flight about the larger of encoding and the run, else about their sum.
python3 - "$OUT" <<'EOF' || status=1
import re, sys
ms = {}
for name in ('flight', 'flight-off', 'flight-app-off', 'flight-gp47-app', 'flight-switch'):
    m = re.search(r'30 ms of encoding each: ([0-9.]+) ms a frame', open(f'{sys.argv[1]}/ws2-{name}.txt').read())
    ms[name] = float(m.group(1)) if m else None
print('ws2 flight: ms a frame: ' + ', '.join(f'{k} {v}' for k, v in ms.items()))
old = [v for k, v in ms.items() if k != 'flight' and v]   # flight-switch's time is of its second half, waiting as before
if not ms['flight'] or not old or ms['flight'] > 0.8 * min(old):
    print('run-metal-host-test: ws2 flight: frames in flight were not faster than the old path by a fifth')
    sys.exit(1)
EOF
ws2 late host-serve HOST_SERVE_SURFACE_LATE=1 -- "${WS2_COMMON[@]}" \
  'display: 2 framebuffers shown by the app; 3 presentations sent, the app answered [01] shown, [12] without a surface, 0 refused by the surface, 1 with nothing new' \
  'host:late surface: given after the display.s first presentation, it showed the last frame at once' \
  'host:[12] frames posted, 100x60 format 2, centre pixel' \
  "app:display: the guest's presentations are shown here: framebuffer [0-9]*, 100x60 BGRA (row [0-9]* bytes) on the overlay surface: no surface yet"
ws2 oldapp host-serve-old WS_FRAMES_WRITTEN_BACK=1 -- 'avf-gpu-ws=2: the gate waits for the app' 'gate PASSED in' 'ws-frames: PASS' \
  'framebuffers A and B got their frames (written back, an app before WS2): yes' 'the trial of 6 s is over' \
  'nmb-remote: the app does not show the display itself (an app before WS2)' \
  'display: the app does not show it (an app before WS2): the framebuffers are written back as before' \
  "'CA Framebuffer' 100x60 BGRA: 2 imports (2 alive, [0-9.]* MiB), 2 write-backs .*; the app refused to show it" \
  'host:display size after the sessions 0$' 'app:unknown op 51\|object call 4 on'
WS2_FLAG=$OUT/ws2-flag-quiet ws2 copyform host-serve MOCK_NMB_COPY_FORM=100x60 -- "${WS2_COMMON[@]}" \
  'quiet: no line of frames, a status line every 10 minutes after the first' '!presentations in [0-9]* s' \
  'display: 2 framebuffers shown by the app; 3 presentations sent, the app answered 2 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new' \
  'post [0-9.]* ms each; 2 with the framebuffer.s bytes behind the app.s GPU copy' \
  'host:2 frames posted, 100x60 format 2, centre pixel' \
  "app:on the overlay surface: shown, copy [0-9.]* ms, from the GPU's copy at its command buffer's end" \
  "app:display: presentation [0-9]*, framebuffer [0-9]*: its bytes are behind the GPU's copy (made from texture [0-9]*) in [0-9]* of 8 rows compared" \
  "app:the GPU reads in its bytes now not the picture, the CPU again not the picture: the bytes never got the render target's writes" \
  "app:display this session: .*2 shown from the GPU's copy, 0 from the framebuffer's bytes; 2 with the framebuffer's bytes behind the copy (16 of 16 rows compared); framebuffer [0-9]*: 1 of 1, framebuffer [0-9]*: 1 of 1; copies added [0-9]* from a render target, 0 from the bytes, 0 refused"
# WS2 part 3, "the trace": ddgpu-trace.txt in the app's files directory (host-serve's HOST_SERVE_FILES) traces from the start
# (rate=0) the command buffers until 2 drew into a framebuffer, dumps the render targets of those begun before the first of them
# was committed (the gate's and framebuffer A's), sets SHENG_DIAG=1 and SHENG_PHASE1_OBS=1 before the device opens (the mock's
# runtime counters and phase-1 observations, all zero) and names what it ignores; the textures over the framebuffers' bytes are
# logged with or without it. A's dump must hold its clear colour, and app/trace-dumps.py must make PNG files of the dumps.
mkdir -p "$OUT/files-trace"
printf 'trace=2 rate=0 dump=1 SHENG_DIAG=1 SHENG_PHASE1_OBS=1 bogus   # a comment\n' > "$OUT/files-trace/ddgpu-trace.txt"
ws2 trace host-serve HOST_SERVE_FILES="$OUT/files-trace" -- "${WS2_COMMON[@]}" \
  "app:trace: ddgpu-trace.txt: trace 2 command buffers into a framebuffer from the start, 0 s into the session or later, then 0 more bursts; dump 1 of them (at most 256 MiB); on now; environment: SHENG_DIAG=1, SHENG_PHASE1_OBS=1; ignored: 'bogus'" \
  "app:display: texture [0-9]* lies over framebuffer [0-9]*'s bytes: 100x60 format 80 type 2 usage 0x5, rows of [0-9]* at 0" \
  'app:trace: textures: .*t[0-9]* 100x60 f80 u0x[0-9a-f]* over b[0-9]* (0.0[0-9] MiB, a framebuffer, rows of [0-9]* at 0' \
  "app:trace: command buffer [0-9]*: framebuffer [0-9]* through texture [0-9]* (its last pass into one), copied at its end; [0-9]* encoders" \
  'app:trace: command buffer [0-9]*: no framebuffer; ' \
  'app:trace: cb [0-9]*: e1 R t[0-9]*(fb[0-9]*):cs d0' 'app:trace: cb [0-9]*: e1 R t[0-9]*:cs d0; e2 B ct t[0-9]*>t[0-9]* (0,0 64x32 to 0,32) {t[0-9]* t[0-9]*}' \
  "app:trace: presentation [0-9]*: framebuffer [0-9]*, drawn by command buffer [0-9]*, from the GPU's copy of its render target" \
  'app:trace: burst done: [0-9]* command buffers traced, 2 of them into a framebuffer; [1-9][0-9]* dumps' \
  'app:trace: command buffer [0-9]*: 1 of 1 dumps written to ddgpu-dumps/' \
  'app:the runtime since the last traced commit: [0-9]* submissions, ' \
  'app:attachments read since the last traced commit: 0 in a loop, 0 unslotted, 0 copies (0.0 KiB); draws 0 plain, 0 fetching the framebuffer' \
  'app:trace this session: [0-9]* command buffers traced, 2 of them into a framebuffer; [0-9]* dumps scheduled'
python3 - "$OUT/files-trace/ddgpu-dumps" <<'EOF' || { echo "run-metal-host-test: ws2 trace: no dump of framebuffer A with its colour"; status=1; }
import glob, sys
for path in sorted(glob.glob(sys.argv[1] + '/cb*-e001-a0-t*-100x60-f80.raw')):
    texels = open(path, 'rb').read()
    at = (30 * 100 + 50) * 4
    if len(texels) == 100 * 60 * 4 and texels[at:at + 4] == bytes([0x99, 0x66, 0x33, 0xff]):
        print('ws2 trace: ' + path.split('/')[-1] + ": framebuffer A's clear colour at its centre")
        sys.exit(0)
sys.exit(1)
EOF
python3 "$R/app/trace-dumps.py" "$OUT/files-trace/ddgpu-dumps" "$OUT/files-trace/png" | sed 's/^/ws2 trace: /'
ls "$OUT/files-trace/png"/cb*-100x60-f80.png > /dev/null 2>&1 || { echo "run-metal-host-test: ws2 trace: trace-dumps.py made no PNG"; status=1; }
# WS2 part 4, "the held presentation": ws-frames draws frames in pieces as CoreAnimation commits a frame of more than 63 render
# targets (WS_FRAMES_SPLIT=63: the framebuffer cleared to a colour the frame does not end with, 62 passes into a texture, committed and
# waited for; test/ws-frames.m). The app holds each piece's presentation: dropped when the next framebuffer pass is into the same
# framebuffer, shown when it is into the other (B's whole frame at A's next pass) or when nothing comes (A's whole frame, 300 ms of
# nothing). The overlay must show A, B, A, B, A in their final colours and never a piece's (1, 0, 0) or (0, 1, 0). With hold=0 in
# ddgpu-trace.txt (nohold) the app shows every presentation as before part 4: the pieces' colours are posted, which is gp37's flicker.
ws2 split host-serve WS_FRAMES_SPLIT=63 -- 'avf-gpu-ws=2: the gate waits for the app' 'gate PASSED in' 'ws-frames: PASS' \
  'ws-frames: frames in pieces completed' 'the trial of 6 s is over' 'host:display size after the sessions 0$' \
  'display: 2 framebuffers shown by the app; 8 presentations sent, the app answered 3 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new, 4 held in the middle of a frame;' \
  'host:5 frames posted, 100x60 format 2, centre pixel RGBA cc cc 33 ff' \
  'host:centre pixels posted, RGBA: 336699ff cc9966ff 33cc33ff 9933ccff cccc33ff$' \
  "app:on the overlay surface: shown, copy [0-9.]* ms, from the GPU's copy at its command buffer's end; a presentation after 48 render passes or more is held until the next pass into a framebuffer, or 50 ms with nothing to run" \
  'app:display: presentation [0-9]*, framebuffer [0-9]* (command buffer [0-9]*): held, 6[0-9] render passes since the last presentation' \
  'app:display: held presentation [0-9]*, framebuffer [0-9]*: dropped: command buffer [0-9]* renders into framebuffer [0-9]* again (the frame went on), after' \
  'app:display: held presentation [0-9]*, framebuffer [0-9]*: shown: no pass into a framebuffer came, after' \
  'app:display: held presentation [0-9]*, framebuffer [0-9]*: shown: command buffer [0-9]* renders into framebuffer [0-9]* (the next frame began), after' \
  'app:display this session: 2 framebuffers, 8 presentations: 3 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new, 4 held;' \
  "app:display this session: .*5 shown from the GPU's copy, 0 from the framebuffer's bytes; .*; held 4: 2 dropped (the frame went on), 1 shown at the next frame's pass, 1 shown with no pass, 0 given up, 0 left; held [0-9.]* ms each"
mkdir -p "$OUT/files-nohold"
printf 'hold=0\n' > "$OUT/files-nohold/ddgpu-trace.txt"
ws2 nohold host-serve WS_FRAMES_SPLIT=63 HOST_SERVE_FILES="$OUT/files-nohold" -- 'gate PASSED in' 'ws-frames: PASS' \
  'ws-frames: frames in pieces completed' \
  'display: 2 framebuffers shown by the app; 8 presentations sent, the app answered 7 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new, 0 held in the middle of a frame;' \
  'host:centre pixels posted, RGBA: ff0000ff 336699ff 00ff00ff cc9966ff 33cc33ff 9933ccff cccc33ff$' \
  'app:trace: ddgpu-trace.txt: no trace; environment: nothing set; held presentations (WS2 part 4): after 0 render passes, 50 ms (off)' \
  "app:from the GPU's copy at its command buffer's end; no presentation is held (hold=0)"
# WS2 part 5, the screen off from the start: no surface until the display has been presented twice; the display's last frame is
# then written to a file (snapDisplay, which the app's displaysnap broadcast calls) while there is still none, and the surface given
# then shows that same frame (B) at once.
ws2 dark host-serve HOST_SERVE_DARK=2 HOST_SERVE_SNAP="$OUT/dark.bmp" -- "${WS2_COMMON[@]}" \
  'display: 2 framebuffers shown by the app; 3 presentations sent, the app answered 0 shown, 2 without a surface, 0 refused by the surface, 1 with nothing new' \
  "host:dark: display snapshot: .*dark.bmp: presentation 2 (framebuffer [0-9]*), 100x60, from the GPU's copy; no surface yet, 2 presentations without one" \
  "host:dark: the surface given after presentation 2 showed the snapshot's frame at once (centre pixel RGBA cc9966ff" \
  "app:display snapshot: .*dark.bmp: presentation 2 (framebuffer [0-9]*), 100x60, from the GPU's copy; no surface yet" \
  "app:display: the overlay's surface came for the first time: 2 presentations came without it; it shows the last one, presentation 2 (framebuffer [0-9]*), at once from the GPU's copy: shown"
# WS2 part 5, gp38's WindowServer restart: the first ws-frames is killed (SIGKILL, as killall -9) in the middle of frames, with a
# presentation held, a command buffer in flight and one never committed (WS_FRAMES_KILLED); the guard removed, a second starts at
# once and must run as the first would have. Each session has a device of its own (mock-nmb numbers them): the first's is released
# with none of its objects alive before the second's opens, and a command buffer using an object of another device would abort.
# restart shared: the same with device=shared in ddgpu-trace.txt (the way before part 5, the fallback): one device, kept.
restart() {
  local ok=1 code1=0 code2=0 server line name=restart${1:+-$1}
  # holdms=2000: the presentation stays held until the kill's end of the connection, also under TSan (61 ms between them there)
  mkdir -p "$OUT/files-$name"
  if [ "${1:-}" = shared ]; then printf 'device=shared holdms=2000\n'; else printf 'holdms=2000\n'; fi > "$OUT/files-$name/ddgpu-trace.txt"
  local serve=(env HOST_SERVE_FILES="$OUT/files-$name" "$OUT/host-serve" "$PORT" 2)
  "${serve[@]}" > "$OUT/server-ws2-$name.txt" 2> "$OUT/server-log-ws2-$name.txt" &
  server=$!
  local run=(env AVF_GPU_WS=2 AVF_REMOTE_METAL_FLAG="$OUT/ws2-flag" AVF_REMOTE_METAL_TRYING=$TRYING AVF_REMOTE_METAL_WATCHDOG_EXIT=86
    METAL2VULKAN_WAIT_SCHED_SURFACE=0)
  "${run[@]}" WS_FRAMES_SPLIT=63 WS_FRAMES_KILLED=1 "$OUT/ws-frames" "$OUT/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" 12 \
    > "$OUT/ws2-$name-1.txt" 2>&1 || code1=$?
  rm -f "$TRYING"   # as the restart in gp38: the guard removed, then WindowServer again
  "${run[@]}" "$OUT/ws-frames" "$OUT/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" 12 > "$OUT/ws2-$name-2.txt" 2>&1 || code2=$?
  wait "$server" || { echo "ws2 $name: host-serve failed"; ok=0; }
  grep 'ws-frames:\|nmb-remote' "$OUT/ws2-$name-1.txt" | cut -c1-250 | sed "s/^/ws2 $name (first): /"
  grep 'AVFRemoteMetal: WindowServer: \(gate\|the display\|display:\|watchdog\)\|ws-frames:' "$OUT/ws2-$name-2.txt" | cut -c1-250 |
    sed "s/^/ws2 $name (second): /"
  sed "s/^/ws2 $name: /" "$OUT/server-ws2-$name.txt"
  grep 'mock-nmb\|session\|held presentation\|failed\|refus' "$OUT/server-log-ws2-$name.txt" | cut -c1-250 | sed "s/^/ws2 $name (app): /"
  [ "$code1" = 137 ] || { echo "ws2 $name: the first ws-frames ended with $code1, not 137 (SIGKILL)"; ok=0; }
  [ "$code2" = 86 ] || { echo "ws2 $name: the second ws-frames ended with $code2, not 86"; ok=0; }
  grep -q 'ws-frames: killed in the middle of frames' "$OUT/ws2-$name-1.txt" || { echo "ws2 $name: the first was not killed mid-frame"; ok=0; }
  for line in 'gate PASSED in' 'ws-frames: PASS' 'ws-frames: 3 frames completed' 'the trial of 6 s is over' \
    'display: 2 framebuffers shown by the app; 3 presentations sent, the app answered 2 shown, 0 without a surface, 0 refused by the surface, 1 with nothing new'; do
    grep -q -- "$line" "$OUT/ws2-$name-2.txt" || { echo "ws2 $name: the second has no line with: $line"; ok=0; }
  done
  for line in 'host-serve: session with .* ended after' 'centre pixel RGBA cc 99 66 ff' 'display size after the sessions 0$'; do
    grep -q -- "$line" "$OUT/server-ws2-$name.txt" || { echo "ws2 $name: host-serve has no line with: $line"; ok=0; }
  done
  [ "$(grep -c 'host-serve: session with' "$OUT/server-ws2-$name.txt")" = 2 ] || { echo "ws2 $name: not two sessions"; ok=0; }
  local held=('display: presentation [0-9]*, framebuffer [0-9]* (command buffer [0-9]*): held, 6[0-9] render passes'
    'display: held presentation [0-9]*, framebuffer [0-9]*: left: the session ended')
  if [ "${1:-}" = shared ]; then
    for line in "${held[@]}" 'mock-nmb: device 1 opened' "trace: ddgpu-trace.txt: no trace; .*; device: the process's one, kept (device=shared)" \
      "session 1: .*the process's one (device=shared), opened in" "session 2: .*the process's one (device=shared), open already" \
      "the process's device kept for the next session (device=shared in ddgpu-trace.txt)" '!mock-nmb: device 2' '!mock-nmb: device 1 released'; do
      case "$line" in
        !*) ! grep -q -- "${line#!}" "$OUT/server-log-ws2-$name.txt" || { echo "ws2 $name: the app's log has: ${line#!}"; ok=0; } ;;
        *) grep -q -- "$line" "$OUT/server-log-ws2-$name.txt" || { echo "ws2 $name: the app's log has no line with: $line"; ok=0; } ;;
      esac
    done
  else
    for line in "${held[@]}" 'mock-nmb: device 1 opened' 'mock-nmb: device 1 released, 0 of its objects alive' 'mock-nmb: device 1 freed' \
      'mock-nmb: device 2 opened' 'mock-nmb: device 2 released, 0 of its objects alive' \
      "session 2: .*the session's own, opened in [0-9.]* ms (0 other sessions' devices open)" \
      "the session's device released in [0-9.]* ms; the next session opens its own"; do
      grep -q -- "$line" "$OUT/server-log-ws2-$name.txt" || { echo "ws2 $name: the app's log has no line with: $line"; ok=0; }
    done
    [ "$(grep -c "the session's device released in" "$OUT/server-log-ws2-$name.txt")" = 2 ] ||
      { echo "ws2 $name: not two devices released"; ok=0; }
    # the first device is gone before the second opens
    awk '/mock-nmb: device 1 freed/ {f = NR} /mock-nmb: device 2 opened/ {o = NR} END {exit !(f && o && f < o)}' \
      "$OUT/server-log-ws2-$name.txt" || { echo "ws2 $name: device 1 was not freed before device 2 opened"; ok=0; }
  fi
  if [ $ok = 1 ]; then echo "run-metal-host-test: ws2 $name ok"; else echo "run-metal-host-test: ws2 $name FAILED"; status=1; fi
  rm -f "$TRYING"
}
restart
restart shared
# WS2 part 5, the default: no flag (AVF_REMOTE_METAL_FLAG names none) and avf-gpu-ws=2 (make-avf-boot.py's with the GPU bundle): the
# port $AVF_GPU_PORT (5100 on the tablet), a gate of 5 s, no trial limit and quiet; nothing ends the process, ws-frames returns after
# its 4 s. A flag saying off keeps WindowServer on AVFSoftMetal (no device).
defaults() {
  local ok=1 code=0 server line
  "$OUT/host-serve" "$PORT" > "$OUT/server-ws2-default.txt" 2> "$OUT/server-log-ws2-default.txt" &
  server=$!
  AVF_GPU_WS=2 AVF_GPU_PORT=$PORT AVF_REMOTE_METAL_FLAG="$OUT/no-such-flag" AVF_REMOTE_METAL_TRYING=$TRYING METAL2VULKAN_WAIT_SCHED_SURFACE=0 \
    "$OUT/ws-frames" "$OUT/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" 4 > "$OUT/ws2-default.txt" 2>&1 || code=$?
  wait "$server" || true
  grep 'AVFRemoteMetal: WindowServer: \(no flag\|gate\|the display\|quiet\|watchdog\)\|ws-frames:' "$OUT/ws2-default.txt" | cut -c1-250 |
    sed 's/^/ws2 default: /'
  [ "$code" = 0 ] || { echo "ws2 default: exit status $code, not 0"; ok=0; }
  for line in "no flag $OUT/no-such-flag: the defaults: port $PORT, a gate of 5 s, no trial limit, quiet (a flag saying off" \
    'gate PASSED in' 'ws-frames: PASS' 'ws-frames: still running after 4 s' '!the trial of'; do
    case "$line" in
      !*) ! grep -q -- "${line#!}" "$OUT/ws2-default.txt" || { echo "ws2 default: a line it must not have: ${line#!}"; ok=0; } ;;
      *) grep -q -- "$line" "$OUT/ws2-default.txt" || { echo "ws2 default: no line with: $line"; ok=0; } ;;
    esac
  done
  grep -q 'centre pixel RGBA cc 99 66 ff' "$OUT/server-ws2-default.txt" || { echo "ws2 default: the overlay did not end with B"; ok=0; }
  rm -f "$TRYING"
  printf 'off   # the tablet GPU off for WindowServer\n' > "$OUT/ws2-flag-off"
  code=0
  AVF_GPU_WS=2 AVF_GPU_PORT=$PORT AVF_REMOTE_METAL_FLAG="$OUT/ws2-flag-off" AVF_REMOTE_METAL_TRYING=$TRYING \
    "$OUT/ws-frames" "$OUT/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" 4 > "$OUT/ws2-off.txt" 2>&1 || code=$?
  grep 'AVFRemoteMetal: WindowServer\|ws-frames:' "$OUT/ws2-off.txt" | cut -c1-250 | sed 's/^/ws2 off: /'
  grep -q "the flag $OUT/ws2-flag-off says off; AVFSoftMetal as before" "$OUT/ws2-off.txt" && grep -q 'ws-frames: no device' "$OUT/ws2-off.txt" &&
    [ ! -e "$TRYING" ] || { echo "ws2 off: not off (status $code)"; ok=0; }
  if [ $ok = 1 ]; then echo "run-metal-host-test: ws2 default and off ok"; else echo "run-metal-host-test: ws2 default and off FAILED"; status=1; fi
  rm -f "$TRYING"
}
defaults
# The apps' Metal device (gpu-app-renderer.md, "The apps' Metal device"): app processes next to WindowServer, each on the first free port of a
# pool, with a session and a device of its own in the app (RemoteGpu.java's pool: host-serve's HOST_SERVE_POOL). WindowServer
# (ws-frames with the defaults: no flag, avf-gpu-ws=2) shows the display. Then, while it stays:
# - two avf-metal-probe -S, named in an apps' list as Weather is in metal/apps.txt (AVF_REMOTE_METAL_APPS stands for the bundle's
#   list and the boot argument avf-gpu-apps), take the list's two ports, pass their tests and keep their connections
#   (AVF_METAL_PROBE_HOLD); their presents draw nothing on the overlay (status 3: WindowServer's display is there);
# - a third, with both ports taken, has no device at once (no wait);
# - a second WindowServer on the pool's third port marks its framebuffers too: refused as the display (session 1 shows it), so
#   they are written back as for an app before WS2 (WS_FRAMES_WRITTEN_BACK) and it passes so.
# The display stays WindowServer's through the others' ends (host-serve's pool lines), and the overlay ends with its B.
apps() {
  local ok=1 code=0 code2=0 c=0 server ws a b line i t0 p1=$((PORT + 10)) p2=$((PORT + 11)) p3=$((PORT + 12))
  printf '# the host test'"'"'s apps\nother-tool 7000\navf-metal-probe %u-%u 20   # two ports\n' "$p1" "$p2" > "$OUT/apps.txt"
  rm -f "$OUT/apps-done" "$OUT/apps-hold"
  HOST_SERVE_POOL=$p1-$p3 HOST_SERVE_POOL_SESSIONS=3 "$OUT/host-serve" "$PORT" > "$OUT/server-apps.txt" 2> "$OUT/server-log-apps.txt" &
  server=$!
  local wsenv=(env AVF_GPU_WS=2 AVF_REMOTE_METAL_FLAG="$OUT/no-such-flag" METAL2VULKAN_WAIT_SCHED_SURFACE=0)
  "${wsenv[@]}" AVF_GPU_PORT=$PORT AVF_REMOTE_METAL_TRYING=$TRYING WS_FRAMES_UNTIL="$OUT/apps-done" \
    "$OUT/ws-frames" "$OUT/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" 120 > "$OUT/apps-ws.txt" 2>&1 &
  ws=$!
  for i in $(seq 600); do grep -q 'ws-frames: \(PASS\|FAIL\|no device\)' "$OUT/apps-ws.txt" && break; sleep 0.1; done
  local probe=(env AVF_REMOTE_METAL_FLAG="$OUT/no-such-flag" AVF_REMOTE_METAL_APPS="$OUT/apps.txt" "$OUT/avf-metal-probe" -S
    -b "$OUT/AVFRemoteMetal.bundle" -f 20)
  AVF_METAL_PROBE_HOLD="$OUT/apps-hold" "${probe[@]}" > "$OUT/apps-probe-1.txt" 2>&1 &
  a=$!
  AVF_METAL_PROBE_HOLD="$OUT/apps-hold" "${probe[@]}" > "$OUT/apps-probe-2.txt" 2>&1 &
  b=$!
  for i in $(seq 1200); do [ "$(cat "$OUT"/apps-probe-[12].txt | grep -c 'holding the connection')" = 2 ] && break; sleep 0.1; done
  t0=$SECONDS
  "${probe[@]}" > "$OUT/apps-probe-3.txt" 2>&1 || c=$?
  local third=$((SECONDS - t0))
  "${wsenv[@]}" AVF_GPU_PORT=$p3 AVF_REMOTE_METAL_TRYING="$TRYING-2" WS_FRAMES_WRITTEN_BACK=1 \
    "$OUT/ws-frames" "$OUT/AVFRemoteMetal.bundle/Contents/MacOS/AVFRemoteMetal" 0 > "$OUT/apps-ws2.txt" 2>&1 || code2=$?
  touch "$OUT/apps-hold"
  wait "$a" || { echo "apps: the first probe failed"; ok=0; }
  wait "$b" || { echo "apps: the second probe failed"; ok=0; }
  touch "$OUT/apps-done"
  wait "$ws" || code=$?
  wait "$server" || { echo "apps: host-serve failed"; ok=0; }
  for i in 1 2 3; do grep 'AVFRemoteMetal: avf-metal-probe\|present: status\|avf-metal-probe: \(PASS\|FAIL\)' "$OUT/apps-probe-$i.txt" |
    cut -c1-250 | sed "s/^/apps probe $i: /"; done
  grep 'ws-frames:\|nmb-remote: the app does not show' "$OUT/apps-ws.txt" "$OUT/apps-ws2.txt" | sed "s|^$OUT/||; s/^/apps: /"
  sed 's/^/apps: /' "$OUT/server-apps.txt"
  grep "mock-nmb: device\|session [0-9]*: \|shows the display\|device released" "$OUT/server-log-apps.txt" | cut -c1-250 | sed 's/^/apps (app): /'
  [ "$code" = 0 ] || { echo "apps: WindowServer's ws-frames ended with $code, not 0"; ok=0; }
  [ "$code2" = 0 ] || { echo "apps: the second ws-frames ended with $code2, not 0"; ok=0; }
  [ "$c" != 0 ] || { echo "apps: the third probe had a device"; ok=0; }
  [ "$third" -le 2 ] || { echo "apps: the third probe took $third s (it must not wait)"; ok=0; }
  for line in 'gate PASSED in' 'ws-frames: PASS' "ws-frames: $OUT/apps-done is there after"; do
    grep -q -- "$line" "$OUT/apps-ws.txt" || { echo "apps: WindowServer's ws-frames has no line with: $line"; ok=0; }
  done
  for line in 'gate PASSED in' 'ws-frames: PASS' 'framebuffers A and B got their frames (written back, an app before WS2): yes'; do
    grep -q -- "$line" "$OUT/apps-ws2.txt" || { echo "apps: the second ws-frames has no line with: $line"; ok=0; }
  done
  for i in 1 2; do
    for line in "the system device (the apps' list $OUT/apps.txt); waiting for the app on a port of $p1-$p2 at most 20 s" \
      "system device for accelerator 0x5afe on port \($p1\|$p2\): mock CPU device (session [23] in the app)" \
      "present: status 3 (0 shown" 'avf-metal-probe: PASS'; do
      grep -q -- "$line" "$OUT/apps-probe-$i.txt" || { echo "apps: probe $i has no line with: $line"; ok=0; }
    done
  done
  [ "$(cat "$OUT"/apps-probe-[12].txt | grep -o "on port \($p1\|$p2\):" | sort -u | wc -l)" -eq 2 ] ||
    { echo "apps: the two probes did not get a port each"; ok=0; }
  grep -q "no system device: nmb-remote: bind port $p2: Address already in use (and every port before it in the pool is taken)" \
    "$OUT/apps-probe-3.txt" || { echo "apps: the third probe did not find the pool full"; ok=0; }
  for line in "pool port $p1: session with avf-metal-probe ended .*; the display then 0x64003c" \
    "pool port $p2: session with avf-metal-probe ended .*; the display then 0x64003c" \
    "pool port $p3: session with ws-frames ended .*; the display then 0x64003c" "host-serve: pool: 3 sessions" \
    'centre pixel RGBA cc 99 66 ff' 'display size after the sessions 0$'; do
    grep -q -- "$line" "$OUT/server-apps.txt" || { echo "apps: host-serve has no line with: $line"; ok=0; }
  done
  for line in "session 1: ws-frames; .*the session's own, opened in [0-9.]* ms (0 other sessions' devices open)" \
    "session [23]: avf-metal-probe; .*(1 other sessions' devices open)" "session [23]: avf-metal-probe; .*(2 other sessions' devices open)" \
    "session 4: ws-frames; .*(3 other sessions' devices open)" 'mock-nmb: device 4 opened' \
    "display: buffer [0-9]*: session 1 (ws-frames) shows the display; this session's framebuffers are written back as before"; do
    grep -q -- "$line" "$OUT/server-log-apps.txt" || { echo "apps: the app's log has no line with: $line"; ok=0; }
  done
  [ "$(grep -c "the session's device released in" "$OUT/server-log-apps.txt")" = 4 ] || { echo "apps: not four devices released"; ok=0; }
  if [ $ok = 1 ]; then echo "run-metal-host-test: apps ok"; else echo "run-metal-host-test: apps FAILED"; status=1; fi
  rm -f "$TRYING" "$TRYING-2"
}
apps
# gp46, the surface hand-off (nmb-remote.c and ddgpu.c, "surface hand-off"): a producer (avf-metal-probe -t H, an app's device) and a
# consumer (-t h with AVF_GPU_HANDOFF=consume, as WindowServer's device is) on two ports of the pool, in one app process as on the
# tablet, meeting through files. The producer draws into a global IOSurface; the consumer reads it back after each step: GPU frames
# handed over in the app (B, D), a CPU write under the lock uploaded (C: the seed moved), a CPU write without it refused by the hash
# (E: that readback the frame before, the next right), and the producer's process gone with its stamp left, refused (F, the same).
# Then the old path, where every readback must be right at once and nothing is handed over: the consumer's switch off
# (AVF_GPU_HANDOFF=0), the producer's (then no stamp: every page uploaded), handoff=0 in the app's ddgpu-trace.txt (both refused the
# query), and an app before gp46 (host-serve-gp46: ddgpu.c built with -DDDGPU_BEFORE_GP46, "unknown op 54").
clang -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -DDDGPU_BEFORE_GP46 -I"$AM/bridge" -I"$R" -I"$HERE/stub" ${SAN:-} \
  -o "$OUT/host-serve-gp45" "$HERE/host-serve.c" "$R/app/ddgpu.c" "$HERE/mock-nmb.c" -lm
handoff() {   # handoff NAME SERVER on|off PRODUCER-ENV CONSUMER-ENV SERVER-ENV
  local name=$1 server=$2 mode=$3 penv=$4 cenv=$5 senv=$6 ok=1 srv pr pcons pc=0 cc=0 p1=$((PORT + 20)) p2=$((PORT + 21)) line i
  local dir=$OUT/handoff-$name
  rm -rf "$dir"
  mkdir -p "$dir/pair" "$dir/files"
  echo 'handoff=0   # the host test: the hand-off off in the app' > "$dir/files/ddgpu-trace.txt"
  env HOST_SERVE_POOL=$p1-$p2 HOST_SERVE_POOL_SESSIONS=2 $senv "$OUT/$server" "$PORT" 0 > "$dir/server.txt" 2> "$dir/server-log.txt" &
  srv=$!
  env AVF_METAL_PROBE_PAIR="$dir/pair" AVF_GPU_PORT=$p1 AVF_REMOTE_METAL_FLAG="$OUT/no-such-flag" $penv \
    "$OUT/avf-metal-probe" -b "$OUT/AVFRemoteMetal.bundle" -t H > "$dir/producer.txt" 2>&1 &
  pr=$!
  env AVF_METAL_PROBE_PAIR="$dir/pair" AVF_GPU_PORT=$p2 AVF_REMOTE_METAL_FLAG="$OUT/no-such-flag" AVF_GPU_HANDOFF=consume \
    AVF_METAL_PROBE_PAIR_GONE=1 $cenv "$OUT/avf-metal-probe" -b "$OUT/AVFRemoteMetal.bundle" -t h > "$dir/consumer.txt" 2>&1 &
  pcons=$!
  wait "$pr" || pc=$?
  # The producer ended without a word: once the app has ended its session (its objects gone), the consumer's step F goes on.
  for i in $(seq 300); do grep -q "pool port $p1: session with avf-metal-probe ended" "$dir/server.txt" && break; sleep 0.1; done
  echo 1 > "$dir/pair/producer-gone"
  wait "$pcons" || cc=$?
  wait "$srv" || { echo "handoff $name: host-serve failed"; ok=0; }
  grep 'pair \|hand-off\|avf-metal-probe: \(PASS\|FAIL\)' "$dir/producer.txt" "$dir/consumer.txt" | sed "s|^$dir/||" | cut -c1-260 |
    sed "s/^/handoff $name: /" || true
  grep 'hand-off\|op 5[45] ' "$dir/server-log.txt" | cut -c1-260 | sed "s/^/handoff $name (app): /" || true
  [ "$pc" = 0 ] && [ "$cc" = 0 ] || { echo "handoff $name: the producer ended with $pc, the consumer with $cc"; ok=0; }
  for line in 'avf-metal-probe: PASS'; do
    grep -q -- "$line" "$dir/producer.txt" || { echo "handoff $name: the producer has no line with: $line"; ok=0; }
    grep -q -- "$line" "$dir/consumer.txt" || { echo "handoff $name: the consumer has no line with: $line"; ok=0; }
  done
  if [ "$mode" = on ]; then
    for line in 'pair consumer: surface [0-9]* imported; the hand-off on' 'pair consumer: B (a GPU frame): right; 1 handed over, 0 uploaded, 0 refused' \
      'pair consumer: C (a CPU write under the lock): right; 0 handed over, 1 uploaded, 0 refused' \
      'pair consumer: D (a GPU frame): right; 1 handed over, 0 uploaded, 0 refused' \
      'pair consumer: E (a CPU write without the lock): the frame before, then right (refused, as expected); 1 handed over, 1 uploaded, 1 refused' \
      'pair consumer: F (a GPU frame, its producer gone): the frame before, then right (refused, as expected); 1 handed over, 1 uploaded, 1 refused' \
      'pair consumer: hand-off state 1: 4 hand-offs (524288 bytes), 3 uploads of the whole surface.s pages (393216 bytes), 2 refused' \
      'pair consumer: 3 frames handed over, [0-9.]* ms after their stamp (worst [0-9.]*), 0 over a second, 0 never handed over' \
      'hand-off: on; 0 surfaces named, 0 stamps; 4 runs handed over in the app (0.50 MiB not uploaded), 3 uploaded with no stamp that fits (0.38 MiB), 2 refused by the app'; do
      grep -q -- "$line" "$dir/consumer.txt" || { echo "handoff $name: the consumer has no line with: $line"; ok=0; }
    done
    grep -q 'pair producer: hand-off state 1, 1 surfaces named, 4 stamps; ending without a disconnect' "$dir/producer.txt" ||
      { echo "handoff $name: the producer did not name and stamp its surface"; ok=0; }
    for line in 'hand-off: buffer [0-9]* took \[0, +131072) of surface [0-9]* from session [0-9]*.s buffer [0-9]* in [0-9.]* ms, in place of an upload' \
      'hand-off of surface [0-9]* \[0, +131072) from session [0-9]*.s buffer [0-9]*: its bytes there are not the guest.s (they hash otherwise); the guest sends the bytes' \
      'hand-off of surface [0-9]* \[0, +131072) from session [0-9]*.s buffer [0-9]*: that buffer is gone (released, or its session ended); the guest sends the bytes' \
      "surface hand-off this session: 1 buffers named as all of a surface's pages; 0 hand-offs into this session's buffers" \
      "surface hand-off this session: 0 buffers named as all of a surface's pages; 2 hand-offs into this session's buffers (0.2 MiB not uploaded, [0-9.]* ms copying), 2 refused"; do
      grep -q -- "$line" "$dir/server-log.txt" || { echo "handoff $name: the app has no line with: $line"; ok=0; }
    done
  else
    for step in 'B (a GPU frame)' 'C (a CPU write under the lock)' 'D (a GPU frame)' 'E (a CPU write without the lock)' 'F (a GPU frame, its producer gone)'; do
      grep -q -- "pair consumer: $step: right; 0 handed over, [0-9]* uploaded, 0 refused" "$dir/consumer.txt" ||
        { echo "handoff $name: the consumer's $step is not right at once with nothing handed over"; ok=0; }
    done
    ! grep -q 'took \[.*in place of an upload' "$dir/server-log.txt" || { echo "handoff $name: the app handed something over"; ok=0; }
  fi
  if [ $ok = 1 ]; then echo "run-metal-host-test: handoff $name ok"; else echo "run-metal-host-test: handoff $name FAILED"; status=1; fi
}
handoff on host-serve on '' '' ''
handoff consumer-off host-serve off '' AVF_GPU_HANDOFF=0 ''
handoff producer-off host-serve off AVF_GPU_HANDOFF=0 '' ''
handoff app-off host-serve off '' '' "HOST_SERVE_FILES=$OUT/handoff-app-off/files"
grep -q 'surface hand-off: off (handoff=0)' "$OUT/handoff-app-off/server-log.txt" &&
  grep -q 'the app hands no surface over (the surface hand-off is off (handoff=0 in ddgpu-trace.txt)); surfaces go both ways as bytes' \
    "$OUT/handoff-app-off/consumer.txt" || { echo "run-metal-host-test: handoff app-off: no line that the app has it off"; status=1; }
handoff gp45-app host-serve-gp45 off '' '' ''
grep -q 'op 54 id 0: unknown op 54' "$OUT/handoff-gp45-app/server-log.txt" &&
  grep -q 'hand-off: refused by the app (handoff=0 there, or an app before gp46)' "$OUT/handoff-gp45-app/consumer.txt" ||
  { echo "run-metal-host-test: handoff gp45-app: the app before gp46 did not refuse the query"; status=1; }
[ "$status" = 0 ] && echo "run-metal-host-test: PASS" || { echo "run-metal-host-test: FAIL (server logs $OUT/server-log-*.txt)"; exit 1; }
