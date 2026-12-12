#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the UEFI firmware for the Android AVF (crosvm on MediaTek GenieZone) VM
# on macOS: Droid-VM/edk2-gunyah in PCI CAM mode plus our AVF patches.
#
#   brew install llvm lld acpica
#   avf/firmware/build.sh            # -> $AVF_WORK/edk2-avf.fd
#
# EDK2_TARGET=RELEASE selects a release build (default DEBUG, verbose serial log).
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${AVF_WORK:-$HERE/../out}
TARGET=${EDK2_TARGET:-DEBUG}
EDK2_GUNYAH_COMMIT=90c4d52c7d11485318bbb4fb9291a15ea1550ab2   # edk2 submodule b7a715f7

LLVM=${LLVM_PREFIX:-/opt/homebrew/opt/llvm}
LLD=${LLD_PREFIX:-/opt/homebrew/opt/lld}
command -v iasl >/dev/null || { echo "error: iasl missing (brew install acpica)" >&2; exit 1; }
[ -x "$LLVM/bin/clang" ] || { echo "error: $LLVM/bin/clang missing (brew install llvm)" >&2; exit 1; }
[ -x "$LLD/bin/ld.lld" ] || { echo "error: $LLD/bin/ld.lld missing (brew install lld)" >&2; exit 1; }

mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)

# One directory with every LLVM tool EDK II's CLANGDWARF and CLANGPDB toolchains call.
mkdir -p "$WORK/tc"
for t in clang clang++ llvm-objcopy llvm-ar llvm-nm llvm-strip llvm-rc llvm-lib; do
  ln -sf "$LLVM/bin/$t" "$WORK/tc/$t"
done
for t in ld.lld lld lld-link; do
  ln -sf "$LLD/bin/$t" "$WORK/tc/$t"
done

cd "$WORK"
[ -d edk2-gunyah/.git ] || git clone https://github.com/Droid-VM/edk2-gunyah.git
cd edk2-gunyah
git checkout -q "$EDK2_GUNYAH_COMMIT"
git submodule update --init --recursive --depth 1
bash scripts/patch.sh

# apply_once DIR PATCH: apply unless it is already applied.
apply_once() {
  if git -C "$1" apply -R --check "$2" 2>/dev/null; then
    echo "already applied: $(basename "$2")"
  else
    git -C "$1" apply "$2"
    echo "applied: $(basename "$2")"
  fi
}
for p in "$HERE"/patches/edk2-gunyah/*.patch; do apply_once . "$p"; done
for p in "$HERE"/patches/edk2/*.patch; do apply_once edk2 "$p"; done

export PATH="$WORK/tc:$PATH"
export CLANGDWARF_BIN="$WORK/tc/"
export CLANG_HOST_BIN=/usr/bin/
export EDK_TOOLS_PATH="$PWD/edk2/BaseTools"
export PACKAGES_PATH="$PWD/edk2:$PWD"
export WORKSPACE="$PWD/build"

# Serial on purpose: VfrCompile's antlr outputs race under parallel make (see edk2-gunyah build.sh).
[ -x edk2/BaseTools/Source/C/bin/GenFw ] || make -C edk2/BaseTools -j1

VERSION="$(bash scripts/version.sh 2>/dev/null || echo darwindroid-avf)"
set --
# edksetup.sh reads unset variables, so relax nounset while sourcing it.
set +u
# shellcheck disable=SC1091
source edk2/edksetup.sh >/dev/null
set -u
mkdir -p "$WORKSPACE"
build -t CLANGDWARF -a AARCH64 -b "$TARGET" -n "$(sysctl -n hw.ncpu 2>/dev/null || echo 4)" \
  -D DISABLE_NEW_DEPRECATED_INTERFACES=TRUE -D FIRMWARE_VER="$VERSION" -D PCI_CAM_MODE=TRUE \
  -p GunyahPkg/GunyahKernel.dsc

cp "$WORKSPACE/Build/GunyahKernel-AARCH64/${TARGET}_CLANGDWARF/FV/GUNYAH_EFI.fd" "$WORK/edk2-avf.fd"
echo "firmware: $WORK/edk2-avf.fd"
