#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build linux-apfs-rw's apfs.ko for the running WSL2 kernel, which make-macos-disk.py loads (sudo insmod sources/linux-apfs-rw/apfs.ko)
# to write the System, Data and Preboot volumes. WSL ships no headers for its kernel (/lib/modules/RELEASE/build dangles), so this
# builds the kernel's own source, microsoft/WSL2-Linux-Kernel at the tag of the running release, with the running configuration
# (/proc/config.gz): its vmlinux gives the symbol versions (CONFIG_MODVERSIONS) the module must carry, and the release string the
# module's vermagic must match. Run as the build user:
#
#   avf/disk/build-apfs-ko.sh            (K=/opt/darwindroid/wsl-kernel, WS=/opt/darwindroid/macOS-DroidVM)
set -euo pipefail

K=${K:-/opt/darwindroid/wsl-kernel}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
release=$(uname -r)                       # 6.18.58.1-microsoft-standard-WSL2
version=${release%%-*}                    # 6.18.58.1
src=$K/WSL2-Linux-Kernel-$version
mkdir -p "$K"
if [ ! -d "$src/.git" ]; then
  git clone -q --depth 1 --branch "linux-msft-wsl-$version" https://github.com/microsoft/WSL2-Linux-Kernel "$src"
fi
cd "$src"
if [ ! -f vmlinux.symvers ]; then
  zcat /proc/config.gz > .config
  make -s olddefconfig
  built=$(make -s LOCALVERSION= kernelrelease)
  [ "$built" = "$release" ] || { echo "kernel release $built is not the running $release" >&2; exit 1; }
  make -s -j"$(nproc)" LOCALVERSION= vmlinux
fi
make -s LOCALVERSION= modules_prepare
cp vmlinux.symvers Module.symvers
make -C "$src" LOCALVERSION= M="$WS/sources/linux-apfs-rw" modules
modinfo -F vermagic "$WS/sources/linux-apfs-rw/apfs.ko"
