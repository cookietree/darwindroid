#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the macOS 27 kernel collection and boot inputs for the Android AVF VM, on the WSL host avf/wsl/bootstrap.sh prepared.
# Run as the build user (not root) with this repository's avf/ directory at $AVF (default: next to this script):
#
#   avf/k27/build.sh [patches|image|inputs|kernel|kexts|kc|all]
#
# Steps (each skips what is there already):
#   patches  avf/patches/xnu-12377 onto the k27 tree (out/k27/xnu, branch k27), as commits, once
#   image    artifacts/boot-inputs: the two boot loaders (EFI) from source (setup-env.py's boot loaders; its "sources --part
#            image" would build the disk tools too, whose apfs.ko needs headers of the running kernel, which WSL lacks)
#   inputs   Apple's files of avf/k27/product-avf.json: the vma2 kernel collection, its DeviceTree, the static trust cache
#   kernel   out/k27/kernel-k27.macho        kc  out/k27/kc-k27.bin
#   kexts    ArmCpu, ArmDTPlatform's RTC, NativeAES, ARMPlatformStandIn, avf/kext's AVFVirtioBlock (the virtio-blk disks on AVF's
#            PCI bus), AVFDisplayLink, AVFAccelerator, AVFInput, AVFVsock (AF_VSOCK over the virtio-vsock function) and AVFBattery, whose
#            sources and kext spec are copied to overlay/kext first,
#            and for the GUI macOS-DroidVM's DroidVMDisplay (with avf/patches/macos-droidvm) and DroidVMEthernet
set -euo pipefail

AVF=${AVF:-$(cd "$(dirname "$0")/.." && pwd)}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
LLVM_VERSION=21
export PATH="$(dirname "$WS")/venv/bin:/usr/lib/llvm-$LLVM_VERSION/bin:$PATH"
STEP=${1:-all}
[ "$(id -u)" -ne 0 ] || { echo "run as the build user, not root (the AppleClang container needs a UID other than 0)" >&2; exit 1; }
cd "$WS"
install -m 644 "$AVF/k27/product-avf.json" configs/product-avf.json
# k27/kc-build27.py runs this first (avf/patches/macos-droidvm/0006): the kept network file system kexts' code lies under the k27
# kernel's __TEXT_EXEC, and it moves that code out of the way (avf/docs/reports/tablet-files.md).
install -m 755 "$AVF/k27/kc-move-text.py" k27/kc-move-text.py
# avf/kext: one spec (NAME.json, read by kc-build27.py through product-avf.json's NATIVE) and one source folder per driver.
for spec in "$AVF"/kext/*.json; do
  name=$(basename "$spec" .json)
  install -m 644 "$spec" "overlay/kext/$name.json"
  install -d "overlay/kext/$name"
  install -m 644 "$AVF/kext/$name"/* "overlay/kext/$name/"
done
# IOStorageFamily's headers for the storage drivers (scripts/build-native-ram-block.py's out/x12377/storage-abi/include, which no step
# of setup-env.py makes): the SDK's IOKit/storage beside an empty TargetConditionals.h, compiled with TARGET_OS_OSX=1 (docs/xnu-12377-port.md).
abi=out/x12377/storage-abi/include
if [ ! -f "$abi/IOKit/storage/IOBlockStorageDevice.h" ]; then
  sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
  install -d "$abi/IOKit"
  cp -r "$sdk/System/Library/Frameworks/Kernel.framework/Headers/IOKit/storage" "$abi/IOKit/"
  : > "$abi/TargetConditionals.h"
fi
# Headers for the GUI kexts (product-avf.json): DroidVMEthernet's IOKit/network from Apple's IONetworkingFamily sources, and
# AVFAccelerator's IOKit/graphics from the SDK's Kernel.framework (as scripts/build-droidvm-gpu.py does for DroidVMGpu).
if [ ! -d sources/IONetworkingFamily ]; then
  git clone -q --depth 1 --branch IONetworkingFamily-188 https://github.com/apple-oss-distributions/IONetworkingFamily.git sources/IONetworkingFamily
fi
if [ ! -e out/x12377/inc-net/IOKit/network ]; then
  install -d out/x12377/inc-net/IOKit
  ln -s "$WS/sources/IONetworkingFamily" out/x12377/inc-net/IOKit/network
fi
if [ ! -e out/x12377/inc-gfx/IOKit/graphics ]; then
  sdk=$(ls -d toolchains/sdks/MacOSX*.sdk | sort -V | tail -1)
  install -d out/x12377/inc-gfx/IOKit
  ln -s "$WS/$sdk/System/Library/Frameworks/Kernel.framework/Headers/IOKit/graphics" out/x12377/inc-gfx/IOKit/graphics
fi
# avf/patches/macos-droidvm: fixes to macOS-DroidVM's own sources (DroidVMDisplay without virtio-gpu). The files they touch are
# made from the checkout's HEAD with every patch applied in order, and replace the working tree's only when they differ (so a kext
# rebuilds only when its source changed). Patches that touch the same lines stack: a check per patch ("applies in reverse") could
# not tell an earlier one was in once a later one had changed its lines.
patches_droidvm=("$AVF"/patches/macos-droidvm/*.patch)
if [ -e "${patches_droidvm[0]}" ]; then
  stage=$(mktemp -d)
  for file in $(sed -n 's|^+++ b/||p' "${patches_droidvm[@]}" | sort -u); do
    install -d "$stage/$(dirname "$file")"
    git show "HEAD:$file" > "$stage/$file"
  done
  for patch in "${patches_droidvm[@]}"; do
    (cd "$stage" && git apply "$patch")
  done
  for file in $(sed -n 's|^+++ b/||p' "${patches_droidvm[@]}" | sort -u); do
    cmp -s "$stage/$file" "$file" || { cp "$stage/$file" "$file"; echo "patched $file ($(cd "$AVF/patches/macos-droidvm" && ls *.patch | tr '\n' ' '))"; }
  done
  rm -rf "$stage"
fi
product() { python3 scripts/product.py --product avf "$@"; }

patches() {
  local tree=out/k27/xnu patch subject applied
  # (Read whole, not piped into grep -q: with pipefail, git log's SIGPIPE would fail the test.)
  applied=$(git -C "$tree" log --format=%s -n 50)
  for patch in "$AVF"/patches/xnu-12377/*.patch; do
    # The first line of the Subject (format-patch folds long ones), found in a recent commit's subject: applied already.
    subject=$(sed -n 's/^Subject: \[PATCH[^]]*\] //p' "$patch")
    if grep -qF -- "$subject" <<<"$applied"; then
      echo "have  $(basename "$patch")"
    else
      git -C "$tree" -c user.name=avf -c user.email=avf@localhost am -q "$patch"
      echo "apply $(basename "$patch")"
    fi
  done
}

image() {
  if [ -f artifacts/boot-inputs/UniXNU.efi ] && [ -f artifacts/boot-inputs/DarwinBoot.efi ]; then
    echo "have  the two boot loaders in artifacts/boot-inputs"
    return
  fi
  python3 - "$(nproc)" <<'PY'
import argparse, importlib.util, sys
spec = importlib.util.spec_from_file_location('setup_env', 'scripts/setup-env.py')
setup_env = importlib.util.module_from_spec(spec)
spec.loader.exec_module(setup_env)
for name in ('UniXNU', 'DarwinBoot', 'NativeRamBlock', 'UniXNU-droidvm', 'edk2'):   # the trees of PARTS['image']
    setup_env.git_pinned(setup_env.LOCK['git'][name])
setup_env.boot_loaders(argparse.Namespace(jobs=int(sys.argv[1])))
PY
}

case $STEP in
  patches) patches ;;
  image) image ;;
  inputs|kernel|kexts|kc) product "$STEP" ;;
  all)
    patches
    image
    product inputs
    product kernel
    product kexts
    product kc
    ;;
  *) echo "usage: $0 [patches|image|inputs|kernel|kexts|kc|all]" >&2; exit 1 ;;
esac
