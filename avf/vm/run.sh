#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run the macOS VM (xnu-macos.json) on the tablet through `adb shell vm run` (no root) and pull the
# serial console log, or put its disks on the device.
#
#   export ANDROID_SERIAL=<adb device>      # see `adb devices`
#   avf/vm/run.sh xnu-fdt          # the macOS VM's FDT (xnu-macos.json, one vCPU) -> $AVF_WORK/vm-xnu.dtb, for its ADT
#   avf/vm/run.sh xnu [seconds]    # edk2-avf.fd + $AVF_WORK/boot.img (avf/k27/make-avf-boot.py) -> DarwinBoot, XNU
#   avf/vm/run.sh disk             # $AVF_WORK/macos.img.gz + macos.img.sum (avf/disk/make-avf-disk.py's macos.img) -> the device
#   avf/vm/run.sh patch [NAME]     # $AVF_WORK/NAME.patch.gz + NAME.sum (avf/disk/make-avf-patch.py) onto a fresh copy of that disk
#   avf/vm/run.sh shell [seconds]  # as xnu, with this script's input on the guest console and the console on its output: the root
#                                  # shell of stage-avf-disk.py --console-shell. On a terminal (macos.sh on the device), Ctrl-C goes
#                                  # to the guest and Ctrl-] stops the VM; `shutdown -h now` in the guest ends it cleanly (kernel
#                                  # patch 0003). Scripted: tail -f IN | run.sh shell > OUT
#
# Logs: $AVF_WORK/console-<mode>.txt (ANSI stripped).
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${AVF_WORK:-$HERE/../out}
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)
MODE=${1:-}
case $MODE in
  xnu-fdt|xnu|disk|patch|shell) ;;
  *) echo "usage: $0 xnu-fdt|xnu [seconds]|disk|patch [name]|shell [seconds]" >&2; exit 1 ;;
esac
SECONDS_LIMIT=${2:-75}
DEV=/data/local/tmp/darwindroid
VM=/apex/com.android.virt/bin/vm
TOPOLOGY=match_host

# Push a file unless the device has it already (same SHA-256): boot disks are hundreds of MB over wireless adb.
push_changed() {
  local local_sum remote_sum
  local_sum=$(shasum -a 256 "$1" | cut -d' ' -f1)
  remote_sum=$(adb shell "sha256sum $2 2>/dev/null || true" | cut -d' ' -f1)   # (a missing file must not end the script)
  [ "$local_sum" = "$remote_sum" ] || adb push "$1" "$2" >/dev/null
}

# boot.img is mostly empty FAT space: with boot.img.gz beside it (gzip -1 of the same file), push that and unpack it on the device.
push_boot_img() {
  local local_sum remote_sum
  local_sum=$(shasum -a 256 "$WORK/boot.img" | cut -d' ' -f1)
  remote_sum=$(adb shell "sha256sum $DEV/boot.img 2>/dev/null || true" | cut -d' ' -f1)
  [ "$local_sum" != "$remote_sum" ] || return 0
  if [ -f "$WORK/boot.img.gz" ] && [ "$(gzip -dc "$WORK/boot.img.gz" | shasum -a 256 | cut -d' ' -f1)" = "$local_sum" ]; then
    adb push "$WORK/boot.img.gz" "$DEV/boot.img.gz" >/dev/null
    adb shell "gzip -dc $DEV/boot.img.gz > $DEV/boot.img && rm $DEV/boot.img.gz"
  else
    adb push "$WORK/boot.img" "$DEV/boot.img" >/dev/null
  fi
}

adb shell "mkdir -p $DEV" </dev/null

case $MODE in
  xnu-fdt)
    # The FDT depends on the configuration (RAM, vCPUs, devices), not on the disk's contents: any image stands in for boot.img.
    adb push "$WORK/edk2-avf.fd" "$DEV/edk2.fd" >/dev/null
    adb shell "test -e $DEV/boot.img || dd if=/dev/zero of=$DEV/boot.img bs=1m count=1 2>/dev/null"
    adb shell "test -e $DEV/macos.img || dd if=/dev/zero of=$DEV/macos.img bs=1m count=1 2>/dev/null"
    CONFIG=xnu-macos.json
    TOPOLOGY=one_cpu
    SECONDS_LIMIT=8
    ;;
  xnu)
    push_changed "$WORK/edk2-avf.fd" "$DEV/edk2.fd"
    push_boot_img
    CONFIG=xnu-macos.json
    TOPOLOGY=one_cpu
    SECONDS_LIMIT=${2:-300}
    ;;
  disk)
    # The disk as make-avf-disk.py made it, kept on the device as macos.img.base: each boot changes macos.img, and a patch (below)
    # applies to the unchanged disk only. The disk is mostly holes: the gzip is unpacked with sparse-write (avf/disk/sparse-write.c,
    # a static aarch64 build in $AVF_WORK), which leaves zero blocks unallocated on /data; Android's toybox dd rejects conv=sparse.
    # macos.img.sum beside the gzip holds the unpacked image's SHA-256 and size (sha256sum macos.img; stat -c %s macos.img); nothing
    # is replaced unless the unpacked file has both. A gzip already on the device with the local size is not pushed again.
    read -r want size < "$WORK/macos.img.sum"
    push_changed "$WORK/sparse-write" "$DEV/sparse-write"
    adb shell "chmod 755 $DEV/sparse-write"
    gz_size=$(wc -c < "$WORK/macos.img.gz" | tr -d ' ')
    [ "$(adb shell "stat -c %s $DEV/macos.img.gz 2>/dev/null || true" | tr -d '\r')" = "$gz_size" ] || adb push "$WORK/macos.img.gz" "$DEV/macos.img.gz"
    adb shell "cd $DEV && rm -f macos.img.base.new && gzip -dc macos.img.gz | ./sparse-write macos.img.base.new && \
      test \"\$(stat -c %s macos.img.base.new)\" = $size && test \"\$(sha256sum macos.img.base.new | cut -d' ' -f1)\" = $want && \
      mv macos.img.base.new macos.img.base && rm macos.img.gz && rm -f macos.img.new && ./sparse-write macos.img.new < macos.img.base && \
      mv macos.img.new macos.img && ls -ls macos.img.base macos.img"
    exit 0
    ;;
  patch)
    # avf/disk/make-avf-patch.py's $AVF_WORK/NAME.patch.gz (the second argument, default stage) and NAME.sum (the patched disk's
    # SHA-256 and size): macos.img becomes a fresh copy of macos.img.base with the patch applied; whatever earlier boots wrote to
    # macos.img is dropped.
    name=${2:-stage}
    read -r want size < "$WORK/$name.sum"
    push_changed "$WORK/sparse-write" "$DEV/sparse-write"
    adb shell "chmod 755 $DEV/sparse-write"
    adb push "$WORK/$name.patch.gz" "$DEV/$name.patch.gz" >/dev/null
    adb shell "cd $DEV && rm -f macos.img.new && ./sparse-write macos.img.new < macos.img.base && \
      gzip -dc $name.patch.gz | ./sparse-write -p macos.img.new && test \"\$(stat -c %s macos.img.new)\" = $size && \
      test \"\$(sha256sum macos.img.new | cut -d' ' -f1)\" = $want && mv macos.img.new macos.img && rm $name.patch.gz && ls -ls macos.img"
    exit 0
    ;;
  shell)
    # On a terminal: macos.sh (pushed beside the VM's files) on a pseudo-terminal of the device, which takes the keys raw and
    # passes Ctrl-C to the guest; Ctrl-] stops the VM. Otherwise (input from a pipe): vm run --console-in must be a pipe (crosvm
    # polls it) and adbd hands a command's input over as a socket, which /dev/stdin cannot reopen, so `cat |` on the device makes
    # the pipe; the console file is followed with tail -f into the adb output, vm run's own messages go to vm.log, printed when it
    # ends, and cat, still waiting for input after the VM stops, is killed. Either way the input reaches XNU's 16550 only because
    # xnu-macos.json sets "console_input_device": "ttyS0" (AVF's default is virtio-console hvc0).
    { push_changed "$WORK/edk2-avf.fd" "$DEV/edk2.fd"; push_boot_img; adb push "$HERE/xnu-macos.json" "$DEV/xnu-macos.json"
      adb push "$HERE/macos.sh" "$DEV/macos.sh"; adb shell "chmod 755 $DEV/macos.sh"; } \
      </dev/null >/dev/null   # (adb shell reads its input: keys typed meanwhile would be lost)
    limit=${2:-86400}
    stop_vm() { adb shell "pkill -f 'console-i[n] /dev/stdin' 2>/dev/null; true" </dev/null >/dev/null 2>&1 || true; }
    if [ -t 0 ]; then
      echo "[run.sh] macOS console; Ctrl-] stops the VM" >&2
      adb shell -t "$DEV/macos.sh" || true   # (no time limit: Ctrl-] or shutdown in the guest ends it)
      stop_vm
      exit 0
    fi
    adb shell -T "cd $DEV && rm -f console.txt vm.log && touch console.txt && { tail -f console.txt & t=\$!; \
      cat | { timeout $limit $VM run --cpu-topology one_cpu --console-in /dev/stdin --console $DEV/console.txt xnu-macos.json \
      > vm.log 2>&1; sleep 1; kill \$t; pkill -P \$\$ -x cat; }; grep -vE 'virtcpufreq|ack_features' vm.log; }" || true
    stop_vm
    adb pull "$DEV/console.txt" "$WORK/console-shell.raw" </dev/null >/dev/null
    sed -E 's/\x1b\[[0-9;?=]*[a-zA-Z]//g' "$WORK/console-shell.raw" | tr -d '\r' > "$WORK/console-shell.txt"
    echo "log: $WORK/console-shell.txt" >&2
    exit 0
    ;;
esac

adb push "$HERE/$CONFIG" "$DEV/$CONFIG" >/dev/null
adb shell "cd $DEV && rm -f console.txt && timeout $SECONDS_LIMIT $VM run --cpu-topology $TOPOLOGY \
  --console $DEV/console.txt --dump-device-tree $DEV/vm.dtb $CONFIG" 2>&1 | grep -vE 'virtcpufreq|ack_features' || true
adb pull "$DEV/console.txt" "$WORK/console-$MODE.raw" >/dev/null
adb pull "$DEV/vm.dtb" "$WORK/vm-${MODE%-fdt}.dtb" >/dev/null 2>&1 || true
sed -E 's/\x1b\[[0-9;?=]*[a-zA-Z]//g' "$WORK/console-$MODE.raw" | tr -d '\r' > "$WORK/console-$MODE.txt"

case $MODE in
  xnu-fdt) echo "fdt: $WORK/vm-xnu.dtb" ;;
  xnu) grep -aiE 'xnu|DarwinBoot|Darwin Kernel|panic|Still waiting|ArmCpu|BSD root' "$WORK/console-$MODE.txt" | head -40 || true ;;
esac
echo "log: $WORK/console-$MODE.txt"
