#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Builds the guest's sound (avf/docs/reports/audio-bluetooth.md) on the WSL host, the way avf/gpu/remote/build-guest.sh builds the GPU
# probe: LLVM's clang for arm64e against the macOS SDK, -Werror, and scripts/apple-ld.py (linker-signed).
#
#   DarwinDroidAudio.driver   guest/DarwinDroidAudio.c, the AudioServerPlugIn coreaudiod loads from /Library/Audio/Plug-Ins/HAL ("Tablet Audio")
#   ddaudio-relay    guest/ddaudio-relay.c, the plug-in's way out when the driver host's sandbox refuses AF_VSOCK (a LaunchDaemon)
#   ddaudio-ctl      guest/ddaudio-ctl.c, shows the device and sets default, volume and mute from the console shell
#
#   bash avf/audio/build-guest.sh [OUT]       -> OUT/guest/{DarwinDroidAudio.driver,ddaudio-relay,ddaudio-ctl} (default $WS/out/avf-audio)
#
# OUT/guest holds the three Mach-O files and nothing else of ours that is executable, so make-avf-boot.py --gpu-bundle OUT/guest puts
# all three CDHashes in the boot's trust cache; stage-guest.py OUT/guest IMAGE copies them to the Data volume. PORT (default 5200)
# goes into the driver's Info.plist (DarwinDroidAudioPort) and must match the relay's -p (stage-guest.py --port) and the app's "audio" extra.
# Environment overrides: AVF, WS, LLVM, PORT.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
AVF=${AVF:-$(cd "$HERE/.." && pwd)}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
PORT=${PORT:-5200}
OUT=$(realpath -m "${1:-$WS/out/avf-audio}")
A=$AVF/audio
cd "$WS"
sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
rm -rf "$OUT/guest" "$OUT/obj"
mkdir -p "$OUT/guest/DarwinDroidAudio.driver/Contents/MacOS" "$OUT/obj"
T=(-target arm64e-apple-macos14.0 -isysroot "$sdk" -std=c11 -O2 -Wall -Wextra -Werror -fvisibility=hidden)
for unit in DarwinDroidAudio ddaudio-relay ddaudio-ctl; do
  "$LLVM/clang" "${T[@]}" -I"$A" -c "$A/guest/$unit.c" -o "$OUT/obj/$unit.o"
done
# apple-ld.py hands relative paths to Darling's ld as they are (from this directory) and takes absolute ones for the SDK only.
O=$(realpath --relative-to="$WS" "$OUT")
python3 scripts/apple-ld.py -bundle -o "$O/guest/DarwinDroidAudio.driver/Contents/MacOS/DarwinDroidAudio" "$O/obj/DarwinDroidAudio.o" \
  -framework CoreFoundation -lSystem
python3 "$A/driver-plist.py" "$OUT/guest/DarwinDroidAudio.driver/Contents/Info.plist" "$PORT"
python3 scripts/apple-ld.py -execute -o "$O/guest/ddaudio-relay" "$O/obj/ddaudio-relay.o" -lSystem
python3 scripts/apple-ld.py -execute -o "$O/guest/ddaudio-ctl" "$O/obj/ddaudio-ctl.o" \
  -framework CoreAudio -framework CoreFoundation -lSystem
for f in DarwinDroidAudio.driver/Contents/MacOS/DarwinDroidAudio ddaudio-relay ddaudio-ctl; do
  [ "$(head -c 4 "$OUT/guest/$f" | od -An -tx1 | tr -d ' ')" = cffaedfe ] || { echo "error: $f is not a 64-bit Mach-O" >&2; exit 1; }
done
echo "$OUT/guest: DarwinDroidAudio.driver ddaudio-relay ddaudio-ctl (port $PORT)"
